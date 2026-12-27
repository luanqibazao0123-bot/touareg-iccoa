/**
 * @file iccoa_ble_hci.c
 * @brief Native QNX 6.6 USB-HCI driver (libusbdi.so.2) for Realtek RTL8761B (0BDA:8771),
 *        Realtek EPATCH ROM patch loader (btrtl), and pure C11 BLE Peripheral +
 *        L2CAP/ATT/GATT UnionShare server for ICCOA CarLink.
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
#if defined(__QNX__) || defined(__QNXNTO__)
#include <sys/poll.h>
#else
#include <poll.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#if defined(__QNX__) || defined(__QNXNTO__)
#include <sys/usbdi.h>
#include <sys/usb100.h>
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_ble_hci.h"
#include "iccoa_rtl8761b_fw.h"

#define TAG "BLE_HCI"

/* ============================================================================
 * 1. Cross-Platform Thread & Lock Primitives
 * ============================================================================ */

#ifdef _WIN32
typedef CRITICAL_SECTION   ble_mutex_t;
typedef CONDITION_VARIABLE ble_cond_t;
typedef HANDLE             ble_thread_t;

static inline void ble_mutex_init(ble_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void ble_mutex_destroy(ble_mutex_t *m) { DeleteCriticalSection(m); }
static inline void ble_mutex_lock(ble_mutex_t *m)    { EnterCriticalSection(m); }
static inline void ble_mutex_unlock(ble_mutex_t *m)  { LeaveCriticalSection(m); }
static ICCOA_UNUSED inline void ble_cond_init(ble_cond_t *c)      { InitializeConditionVariable(c); }
static ICCOA_UNUSED inline void ble_cond_destroy(ble_cond_t *c)   { (void)c; }
static ICCOA_UNUSED inline void ble_cond_signal(ble_cond_t *c)    { WakeConditionVariable(c); }
static ICCOA_UNUSED inline void ble_cond_broadcast(ble_cond_t *c) { WakeAllConditionVariable(c); }
static ICCOA_UNUSED inline bool ble_cond_timedwait(ble_cond_t *c, ble_mutex_t *m, uint32_t ms) {
    return SleepConditionVariableCS(c, m, (DWORD)ms) != 0;
}
#else
typedef pthread_mutex_t ble_mutex_t;
typedef pthread_cond_t  ble_cond_t;
typedef pthread_t       ble_thread_t;

static inline void ble_mutex_init(ble_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void ble_mutex_destroy(ble_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void ble_mutex_lock(ble_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void ble_mutex_unlock(ble_mutex_t *m)  { pthread_mutex_unlock(m); }
static ICCOA_UNUSED inline void ble_cond_init(ble_cond_t *c)      { pthread_cond_init(c, NULL); }
static ICCOA_UNUSED inline void ble_cond_destroy(ble_cond_t *c)   { pthread_cond_destroy(c); }
static ICCOA_UNUSED inline void ble_cond_signal(ble_cond_t *c)    { pthread_cond_signal(c); }
static ICCOA_UNUSED inline void ble_cond_broadcast(ble_cond_t *c) { pthread_cond_broadcast(c); }
static ICCOA_UNUSED inline bool ble_cond_timedwait(ble_cond_t *c, ble_mutex_t *m, uint32_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)((ms % 1000u) * 1000000u);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(c, m, &ts) == 0;
}
#endif

/* ============================================================================
 * 1b. Cross-Platform Loopback UDP Socket Helpers (Shared BT Hub Proxy Client)
 * ============================================================================ */

#ifdef _WIN32
typedef SOCKET ble_sock_t;
#define BLE_INVALID_SOCK INVALID_SOCKET

static LONG g_ble_wsa_init = 0;
static void ble_ensure_wsa(void) {
    if (InterlockedCompareExchange(&g_ble_wsa_init, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}

static void ble_sock_close(ble_sock_t *s) {
    if (s && *s != BLE_INVALID_SOCK) {
        closesocket(*s);
        *s = BLE_INVALID_SOCK;
    }
}

static void ble_sock_set_nonblock(ble_sock_t s) {
    u_long nb = 1u;
    (void)ioctlsocket(s, FIONBIO, &nb);
}

static int ble_sock_wait_readable(ble_sock_t s, uint32_t timeout_ms) {
    if (s == BLE_INVALID_SOCK) return -1;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    struct timeval tv;
    tv.tv_sec  = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
    int rc = select(0, &rfds, NULL, NULL, &tv);
    if (rc < 0) return -1;
    return (rc > 0 && FD_ISSET(s, &rfds)) ? 1 : 0;
}

static int ble_sock_recv_dgram(ble_sock_t s, char *buf, size_t cap) {
    if (s == BLE_INVALID_SOCK || !buf || cap == 0u) return -1;
    int n = recvfrom(s, buf, (int)cap, 0, NULL, NULL);
    if (n == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINTR || err == WSAECONNRESET) {
            return 0;
        }
        return -1;
    }
    return n;
}
#else
typedef int ble_sock_t;
#define BLE_INVALID_SOCK (-1)

static void ble_ensure_wsa(void) {
}

static void ble_sock_close(ble_sock_t *s) {
    if (s && *s != BLE_INVALID_SOCK) {
        close(*s);
        *s = BLE_INVALID_SOCK;
    }
}

static void ble_sock_set_nonblock(ble_sock_t s) {
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
    }
}

static int ble_sock_wait_readable(ble_sock_t s, uint32_t timeout_ms) {
    if (s == BLE_INVALID_SOCK) return -1;
    struct pollfd pfd;
    pfd.fd      = s;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, (int)timeout_ms);
    if (rc < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    return (rc > 0 && (pfd.revents & POLLIN) != 0) ? 1 : 0;
}

static int ble_sock_recv_dgram(ble_sock_t s, char *buf, size_t cap) {
    if (s == BLE_INVALID_SOCK || !buf || cap == 0u) return -1;
    ssize_t n = recvfrom(s, buf, cap, 0, NULL, NULL);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNREFUSED) {
            return 0;
        }
        return -1;
    }
    return (int)n;
}
#endif

static ble_sock_t ble_sock_open_udp_loopback(uint16_t preferred_port, uint16_t *out_bound_port) {
    ble_ensure_wsa();
    ble_sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BLE_INVALID_SOCK) {
        return BLE_INVALID_SOCK;
    }
    ble_sock_set_nonblock(s);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family      = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port        = htons(preferred_port);

    if (bind(s, (const struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
        if (preferred_port == 0u) {
            ble_sock_close(&s);
            return BLE_INVALID_SOCK;
        }
        /* Preferred port (e.g. 50442) occupied -> bind ephemeral port & report actual reply_port */
        sin.sin_port = htons(0u);
        if (bind(s, (const struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
            ble_sock_close(&s);
            return BLE_INVALID_SOCK;
        }
    }

    struct sockaddr_in actual;
    memset(&actual, 0, sizeof(actual));
    socklen_t alen = (socklen_t)sizeof(actual);
    if (getsockname(s, (struct sockaddr *)&actual, &alen) != 0) {
        ble_sock_close(&s);
        return BLE_INVALID_SOCK;
    }
    if (out_bound_port) {
        *out_bound_port = ntohs(actual.sin_port);
    }
    return s;
}

static int ble_sock_sendto_loopback(ble_sock_t s, uint16_t dst_port, const char *buf, size_t len) {
    if (s == BLE_INVALID_SOCK || dst_port == 0u || !buf || len == 0u) {
        return ICCOA_ERR_INVAL;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port        = htons(dst_port);
#ifdef _WIN32
    int sent = sendto(s, buf, (int)len, 0, (const struct sockaddr *)&dst, (int)sizeof(dst));
    return (sent == (int)len) ? ICCOA_OK : ICCOA_ERR_IO;
#else
    ssize_t sent = sendto(s, buf, len, 0, (const struct sockaddr *)&dst, (socklen_t)sizeof(dst));
    return (sent == (ssize_t)len) ? ICCOA_OK : ICCOA_ERR_IO;
#endif
}

/* ============================================================================
 * 2. Pure Helpers: USB Filter, Channel->Freq, Realtek EPATCH Parser
 * ============================================================================ */

bool iccoa_ble_usb_is_supported_dongle(uint16_t vid, uint16_t pid) {
    /* Strict whitelist: ONLY Realtek RTL8761B family USB Bluetooth dongles.
     * Guaranteed zero intrusion on Apple (0x05AC), Huawei/Honor (0x12D1/0x339B),
     * Samsung (0x04E8), Google AOA (0x18D1), and all other USB devices. */
    if (vid != ICCOA_BLE_USB_VID_REALTEK) {
        return false;
    }
    return pid == ICCOA_BLE_USB_PID_RTL8761B_8771 ||
           pid == ICCOA_BLE_USB_PID_RTL8761B_A725 ||
           pid == ICCOA_BLE_USB_PID_RTL8761B_877B ||
           pid == ICCOA_BLE_USB_PID_RTL8761B_B85B;
}

bool iccoa_ble_usb_is_bt_hci_interface(uint8_t cls, uint8_t sub, uint8_t proto) {
    return cls == ICCOA_BLE_USB_CLASS_WIRELESS &&
           sub == ICCOA_BLE_USB_SUBCLASS_RF &&
           proto == ICCOA_BLE_USB_PROTO_BT;
}

uint16_t iccoa_ble_wifi_channel_to_freq(uint16_t channel) {
    if (channel >= 1u && channel <= 13u) {
        return (uint16_t)(2407u + channel * 5u);
    }
    if (channel == 14u) {
        return 2484u;
    }
    if (channel >= 32u && channel <= 177u) {
        return (uint16_t)(5000u + channel * 5u);
    }
    return 0u;
}

int iccoa_ble_qnx_acl_tx_classify(bool done, bool still_in_flight,
                                  bool attached, bool closing,
                                  bool guard_timed_out,
                                  int st_rc, uint32_t status,
                                  uint32_t xfer_len, size_t req_len,
                                  bool *out_is_stall,
                                  bool *out_is_unplugged) {
    uint32_t urb_st  = status & ICCOA_BLE_USBD_URB_STATUS_MASK;
    uint32_t usb_st  = status & ICCOA_BLE_USBD_USB_STATUS_MASK;
    bool is_stall    = (usb_st == ICCOA_BLE_USBD_STATUS_STALL);
    bool is_timeout  = ((urb_st & ICCOA_BLE_USBD_STATUS_TIMEOUT) != 0u);
    bool is_aborted  = ((urb_st & ICCOA_BLE_USBD_STATUS_ABORTED) != 0u);
    bool is_noanswer = (usb_st == ICCOA_BLE_USBD_STATUS_DEV_NOANSWER);
    bool unplugged   = (!attached || closing || (done && is_noanswer));

    if (out_is_stall) {
        *out_is_stall = (done && is_stall);
    }
    if (out_is_unplugged) {
        *out_is_unplugged = unplugged;
    }

    if (done && !still_in_flight &&
        st_rc == 0 &&
        urb_st == ICCOA_BLE_USBD_STATUS_CMP &&
        usb_st == 0u &&
        req_len > 0u &&
        xfer_len == (uint32_t)req_len) {
        return ICCOA_OK;
    }

    if (unplugged) {
        return ICCOA_ERR_USB_UNPLUGGED;
    }
    if (!done || still_in_flight) {
        return ICCOA_ERR_TIMEOUT;
    }
    if (is_timeout || (guard_timed_out && is_aborted)) {
        return ICCOA_ERR_TIMEOUT;
    }
    return ICCOA_ERR_IO;
}

int iccoa_rtl_epatch_select_patch(const uint8_t *fw, size_t fw_len,
                                  uint8_t rom_ver,
                                  iccoa_rtl_epatch_info_t *out) {
    static const uint8_t k_magic[8] = { 'R', 'e', 'a', 'l', 't', 'e', 'c', 'h' };
    if (!fw || !out || fw_len < 18u) {
        return ICCOA_ERR_INVAL;
    }
    memset(out, 0, sizeof(*out));

    if (memcmp(fw, k_magic, sizeof(k_magic)) != 0) {
        return ICCOA_ERR_PROTO;
    }
    uint32_t tail_sig = iccoa_rd_le32(fw + fw_len - 4u);
    if (tail_sig != ICCOA_RTL_EPATCH_EXT_SIG_LE32) {
        return ICCOA_ERR_CRC;
    }

    uint32_t fw_ver = iccoa_rd_le32(fw + 8u);
    uint16_t num_patches = iccoa_rd_le16(fw + 12u);
    if (num_patches == 0u || num_patches > 32u) {
        return ICCOA_ERR_PROTO;
    }

    size_t table_end = 14u + (size_t)num_patches * 8u;
    if (table_end > fw_len - 4u) {
        return ICCOA_ERR_PROTO;
    }

    const uint8_t *chip_ids_p   = fw + 14u;
    const uint8_t *patch_lens_p = chip_ids_p + (size_t)num_patches * 2u;
    const uint8_t *patch_offs_p = patch_lens_p + (size_t)num_patches * 2u;

    /* Walk backwards from tail signature to parse optional extension project_id (Linux btrtl.c) */
    size_t pos = fw_len - 4u;
    while (pos > table_end) {
        uint8_t opcode = fw[pos - 1u];
        if (opcode == 0xFFu) {
            break;
        }
        if (pos < 2u) {
            break;
        }
        uint8_t ext_len = fw[pos - 2u];
        if (pos < (size_t)ext_len + 2u || (pos - 2u - ext_len) < table_end) {
            break;
        }
        if (opcode == 0x00u && ext_len >= 1u) {
            out->project_id = fw[pos - 2u - ext_len];
            out->has_project_id = true;
        }
        pos = pos - 2u - ext_len;
    }

    /* Linux btrtl.c rule: chip_id == rom_ver + 1 */
    uint16_t wanted_chip_id = (uint16_t)((uint16_t)rom_ver + 1u);
    for (uint16_t i = 0; i < num_patches; i++) {
        uint16_t cid  = iccoa_rd_le16(chip_ids_p + (size_t)i * 2u);
        uint16_t plen = iccoa_rd_le16(patch_lens_p + (size_t)i * 2u);
        uint32_t poff = iccoa_rd_le32(patch_offs_p + (size_t)i * 4u);
        if (cid == wanted_chip_id) {
            if (plen < 4u || (size_t)poff < table_end ||
                (size_t)poff + (size_t)plen > fw_len - 4u) {
                return ICCOA_ERR_PROTO;
            }
            out->fw_version       = fw_ver;
            out->num_patches      = num_patches;
            out->selected_chip_id = cid;
            out->patch_len        = plen;
            out->patch_offset     = poff;
            return ICCOA_OK;
        }
    }
    return ICCOA_ERR_NOT_FOUND;
}

int iccoa_rtl_epatch_build_payload(const uint8_t *fw, size_t fw_len,
                                   uint8_t rom_ver,
                                   const uint8_t *cfg, size_t cfg_len,
                                   uint8_t **out_buf, size_t *out_len,
                                   uint32_t *out_fw_ver) {
    if (!fw || !out_buf || !out_len || (cfg_len > 0u && !cfg)) {
        return ICCOA_ERR_INVAL;
    }
    *out_buf = NULL;
    *out_len = 0u;

    iccoa_rtl_epatch_info_t info;
    int rc = iccoa_rtl_epatch_select_patch(fw, fw_len, rom_ver, &info);
    if (rc != ICCOA_OK) {
        return rc;
    }

    size_t total_len = (size_t)info.patch_len + cfg_len;
    uint8_t *buf = (uint8_t *)malloc(total_len);
    if (!buf) {
        return ICCOA_ERR_NOMEM;
    }

    memcpy(buf, fw + info.patch_offset, info.patch_len);
    /* Linux btrtl.c: replace the last 4 bytes of the selected patch with fw_version (LE32),
     * then append optional RTL8761B config blob immediately after. */
    iccoa_wr_le32(buf + info.patch_len - 4u, info.fw_version);
    if (cfg_len > 0u) {
        memcpy(buf + info.patch_len, cfg, cfg_len);
    }

    *out_buf = buf;
    *out_len = total_len;
    if (out_fw_ver) {
        *out_fw_ver = info.fw_version;
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 3. Configuration Defaults, ICCOA 0xFCFB ADV/ScanRsp & UnionShare JSON
 * ============================================================================ */

void iccoa_ble_hci_config_init_defaults(iccoa_ble_hci_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->proto_major      = 1u;
    cfg->proto_minor      = 5u;
    cfg->rssi_threshold   = (int8_t)ICCOA_BLE_DEFAULT_RSSI_THRESHOLD;
    cfg->adv_interval_min = 0x00A0u; /* 100 ms */
    cfg->adv_interval_max = 0x0140u; /* 200 ms */
    cfg->cmd_timeout_ms   = 2000u;

    snprintf(cfg->fw_override_path, sizeof(cfg->fw_override_path), "%s",
             ICCOA_RTL8761B_FW_OVERRIDE_PATH);
    snprintf(cfg->cfg_override_path, sizeof(cfg->cfg_override_path), "%s",
             ICCOA_RTL8761B_CFG_OVERRIDE_PATH);

    snprintf(cfg->hub_port_file, sizeof(cfg->hub_port_file), "%s",
             ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE);
    cfg->hub_ttl_sec          = ICCOA_BLE_BT_HUB_TTL_SEC;
    cfg->hub_sync_interval_ms = ICCOA_BLE_BT_HUB_SYNC_INTERVAL_MS;
    cfg->hub_reply_port       = ICCOA_BLE_BT_HUB_DEFAULT_REPLY_PORT;

    snprintf(cfg->wifi.car_name, sizeof(cfg->wifi.car_name), "%s", ICCOA_DEFAULT_SHORT_NAME);
    snprintf(cfg->wifi.ssid, sizeof(cfg->wifi.ssid), "VW_Touareg_5G");
    snprintf(cfg->wifi.psk, sizeof(cfg->wifi.psk), "12345678");
    /* Samsung S26U LA6/p.v() skips setBssid() ONLY for "" or "02:00:00:00:00:00" (all-zero fails!) */
    snprintf(cfg->wifi.bssid, sizeof(cfg->wifi.bssid), "02:00:00:00:00:00");
    snprintf(cfg->wifi.ip, sizeof(cfg->wifi.ip), "10.174.189.1");
    cfg->wifi.port      = ICCOA_PORT_AUTH;
    cfg->wifi.channel   = 149u;
    cfg->wifi.freq_mhz  = 5745u;
    cfg->wifi.wifi_type = ICCOA_BLE_WIFI_TYPE_SOFTAP;
    snprintf(cfg->wifi.wifi_pin, sizeof(cfg->wifi.wifi_pin), "%s", ICCOA_DEFAULT_WIFI_PIN);
}

static const char *ble_effective_wifi_pin(const iccoa_ble_wifi_creds_t *creds) {
    if (creds && iccoa_wifi_pin_is_valid(creds->wifi_pin)) {
        return creds->wifi_pin;
    }
    return ICCOA_DEFAULT_WIFI_PIN;
}

bool iccoa_ble_verify_client_pin(const char *pin_or_auth, const char *expected_pin) {
    if (!pin_or_auth) {
        return false;
    }
    const char *s = pin_or_auth;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t' ||
                        s[len - 1u] == '\r' || s[len - 1u] == '\n')) {
        len--;
    }
    if (len == 0u) {
        return false;
    }
    /* Paired device fast-reconnect auth JSON (e.g. {"authCode":...} or outer-escaped JSON) */
    if (s[0] == '{' && memchr(s, '}', len) != NULL) {
        return true;
    }
    if (len >= 4u && s[0] == '"' && s[1] == '{' && s[len - 1u] == '"' &&
        memchr(s, '}', len) != NULL) {
        return true;
    }
    if (len >= 5u && s[0] == '\\' && s[1] == '"' && s[2] == '{' &&
        memchr(s, '}', len) != NULL) {
        return true;
    }
    const char *exp = (expected_pin && iccoa_wifi_pin_is_valid(expected_pin))
                    ? expected_pin
                    : ICCOA_DEFAULT_WIFI_PIN;
    return (len == 6u && memcmp(s, exp, 6u) == 0);
}

bool iccoa_ble_verify_client_pin_ex(const char *pin_or_auth,
                                    const char *expected_pin,
                                    const char *client_id,
                                    const char *const *trusted_ids,
                                    size_t trusted_count,
                                    bool *out_trusted_reconnect) {
    if (out_trusted_reconnect) {
        *out_trusted_reconnect = false;
    }
    const char *s = pin_or_auth ? pin_or_auth : "";
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t' ||
                        s[len - 1u] == '\r' || s[len - 1u] == '\n')) {
        len--;
    }
    /* Non-empty pinCodeOrAuthentication: ALWAYS strictly verify (wrong PIN is never bypassed!) */
    if (len > 0u) {
        return iccoa_ble_verify_client_pin(pin_or_auth, expected_pin);
    }
    /* Empty/omitted pinCodeOrAuthentication (S26U secondary reconnect):
     * allow ONLY when client_id exactly matches a persisted paired peer in trusted_ids[]. */
    if (!client_id || client_id[0] == '\0' || !trusted_ids || trusted_count == 0u) {
        return false;
    }
    size_t limit = ICCOA_MIN(trusted_count, (size_t)ICCOA_BLE_MAX_TRUSTED_IDS);
    for (size_t i = 0u; i < limit; i++) {
        if (trusted_ids[i] && trusted_ids[i][0] != '\0' &&
            strcmp(client_id, trusted_ids[i]) == 0) {
            if (out_trusted_reconnect) {
                *out_trusted_reconnect = true;
            }
            return true;
        }
    }
    return false;
}

bool iccoa_ble_is_vivo_push_pin_flow(const iccoa_ble_client_info_t *cinfo) {
    if (!cinfo || cinfo->id[0] == '\0' || cinfo->model[0] == '\0') {
        return false;
    }
    if (strncmp(cinfo->name, "ConTest_", 8) != 0) {
        return false;
    }
    const char *p = cinfo->pin_or_auth;
    size_t len = strlen(p);
    if (len != 6u) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char ch = (unsigned char)p[i];
        if (!((ch >= '0' && ch <= '9') ||
              (ch >= 'A' && ch <= 'Z') ||
              (ch >= 'a' && ch <= 'z'))) {
            return false;
        }
    }
    return true;
}

static bool ble_strict_pin_flag_set(void) {
#ifdef _WIN32
    return false;
#else
    struct stat st;
    return stat("/tmp/iccoa_strict_ble_pin", &st) == 0;
#endif
}

int iccoa_hci_parse_num_comp_pkts(const uint8_t *evt, size_t evt_len,
                                  iccoa_hci_ncp_entry_t *out_entries,
                                  size_t max_entries) {
    if (!evt || evt_len < 3u) {
        return ICCOA_ERR_INVAL;
    }
    if (evt[0] != ICCOA_HCI_EVT_NUM_COMP_PKTS) {
        return ICCOA_ERR_PROTO;
    }
    uint8_t plen = evt[1];
    if (plen < 1u || evt_len < (size_t)2u + (size_t)plen) {
        return ICCOA_ERR_PROTO;
    }
    const uint8_t *params = evt + 2u;
    uint8_t num_handles = params[0];
    /* Bluetooth Core Spec Vol 2 Part E §7.7.19 non-interleaved layout:
     *   params[0]                   = Number_of_Handles (N)
     *   params[1 + 2*i]             = Connection_Handle[i] (LE16, bits 0..11)
     *   params[1 + 2*N + 2*i]       = HC_Num_Of_Completed_Packets[i] (LE16) */
    if ((size_t)plen < 1u + 4u * (size_t)num_handles) {
        return ICCOA_ERR_PROTO;
    }
    for (size_t i = 0u; i < (size_t)num_handles; i++) {
        uint16_t hdl = (uint16_t)(iccoa_rd_le16(params + 1u + 2u * i) & 0x0FFFu);
        uint16_t cnt = iccoa_rd_le16(params + 1u + 2u * (size_t)num_handles + 2u * i);
        if (out_entries && i < max_entries) {
            out_entries[i].handle    = hdl;
            out_entries[i].completed = cnt;
        }
    }
    return (int)num_handles;
}

int iccoa_ble_build_adv_data(const iccoa_ble_hci_config_t *cfg,
                             const uint8_t car_id_6b[6],
                             uint8_t serial,
                             uint8_t out_data[31],
                             uint8_t *out_len) {
    if (!cfg || !car_id_6b || !out_data || !out_len) {
        return ICCOA_ERR_INVAL;
    }
    memset(out_data, 0, 31u);
    size_t pos = 0u;

    /* AD Struct 1: Flags (0x01) = LE General Discoverable | BR/EDR Not Supported */
    out_data[pos++] = 0x02u;
    out_data[pos++] = 0x01u;
    out_data[pos++] = 0x06u;

    /* AD Struct 2: Complete List of 16-bit Service UUIDs (0x03) = 0xFCFB (ICCOA) */
    out_data[pos++] = 0x03u;
    out_data[pos++] = 0x03u;
    iccoa_wr_le16(out_data + pos, ICCOA_BLE_ADV_UUID_ICCOA);
    pos += 2u;

    /* AD Struct 3: 16-bit Service Data (0x16), UUID 0x0001
     * Layout per wireless_s26u_proto.md (16B broadcast, or 18B with targetPhoneHash):
     *   [0]     major (uint8, e.g. 1)
     *   [1]     minor (uint8, e.g. 5)
     *   [2]     serial (uint8)
     *   [3..8]  car_id (6B raw MSB-first; S26U formats as XX:XX:XX:XX:XX:XX classic BT MAC)
     *   [9..10] vendor_id (2B)
     *   [11..12] product_id (2B)
     *   [13..14] vendor_data (2B)
     *   [15]    rssiThreshold (int8, e.g. -60 dBm = 0xC4)
     *   [16..17] optional targetPhoneHash (uint16 BE) */
    uint8_t svc_payload_len = cfg->use_target_phone_hash ? 18u : 16u;
    if (pos + 4u + svc_payload_len > 31u) {
        return ICCOA_ERR_OVERFLOW;
    }
    out_data[pos++] = (uint8_t)(1u + 2u + svc_payload_len);
    out_data[pos++] = 0x16u;
    iccoa_wr_le16(out_data + pos, ICCOA_BLE_ADV_UUID_SVC_DATA_1);
    pos += 2u;

    out_data[pos++] = cfg->proto_major ? cfg->proto_major : 1u;
    out_data[pos++] = cfg->proto_minor;
    out_data[pos++] = serial;
    memcpy(out_data + pos, car_id_6b, 6u);
    pos += 6u;
    out_data[pos++] = cfg->vendor_id[0];
    out_data[pos++] = cfg->vendor_id[1];
    out_data[pos++] = cfg->product_id[0];
    out_data[pos++] = cfg->product_id[1];
    out_data[pos++] = cfg->vendor_data[0];
    out_data[pos++] = cfg->vendor_data[1];
    out_data[pos++] = (uint8_t)cfg->rssi_threshold;
    if (cfg->use_target_phone_hash) {
        iccoa_wr_be16(out_data + pos, cfg->target_phone_hash);
        pos += 2u;
    }

    *out_len = (uint8_t)pos;
    return ICCOA_OK;
}

int iccoa_ble_build_scan_rsp_data(const char *car_name,
                                  int8_t tx_power_dbm,
                                  uint8_t out_data[31],
                                  uint8_t *out_len) {
    if (!out_data || !out_len) {
        return ICCOA_ERR_INVAL;
    }
    memset(out_data, 0, 31u);
    const char *name = (car_name && car_name[0] != '\0') ? car_name : ICCOA_DEFAULT_SHORT_NAME;
    size_t nlen = strlen(name);
    if (nlen > 16u) {
        nlen = 16u;
    }

    size_t pos = 0u;
    /* AD Struct 1: 16-bit Service Data (0x16), UUID 0x0002, mandatory 16-byte NUL-padded name */
    out_data[pos++] = (uint8_t)(1u + 2u + 16u); /* 19 = 0x13 */
    out_data[pos++] = 0x16u;
    iccoa_wr_le16(out_data + pos, ICCOA_BLE_ADV_UUID_SVC_DATA_2);
    pos += 2u;
    memcpy(out_data + pos, name, nlen);
    /* Remaining bytes up to 16 are already 0x00 (trimmed cleanly by Android String.trim()) */
    pos += 16u;

    /* AD Struct 2: TX Power Level (0x0A), 3 bytes -> total 23 <= 31 bytes */
    out_data[pos++] = 0x02u;
    out_data[pos++] = 0x0Au;
    out_data[pos++] = (uint8_t)tx_power_dbm;

    *out_len = (uint8_t)pos;
    return ICCOA_OK;
}

static int json_append_raw(char *dst, size_t cap, size_t *pos, const char *s) {
    size_t slen = strlen(s);
    if (*pos + slen >= cap) {
        return ICCOA_ERR_OVERFLOW;
    }
    memcpy(dst + *pos, s, slen);
    *pos += slen;
    dst[*pos] = '\0';
    return ICCOA_OK;
}

static int json_append_escaped_str(char *dst, size_t cap, size_t *pos, const char *s) {
    if (!s) {
        s = "";
    }
    if (json_append_raw(dst, cap, pos, "\"") != ICCOA_OK) {
        return ICCOA_ERR_OVERFLOW;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char tmp[8];
        if (*p == '"' || *p == '\\') {
            tmp[0] = '\\';
            tmp[1] = (char)*p;
            tmp[2] = '\0';
        } else if (*p == '\n') {
            tmp[0] = '\\'; tmp[1] = 'n'; tmp[2] = '\0';
        } else if (*p == '\r') {
            tmp[0] = '\\'; tmp[1] = 'r'; tmp[2] = '\0';
        } else if (*p == '\t') {
            tmp[0] = '\\'; tmp[1] = 't'; tmp[2] = '\0';
        } else if (*p < 0x20u) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned)*p);
        } else {
            tmp[0] = (char)*p;
            tmp[1] = '\0';
        }
        if (json_append_raw(dst, cap, pos, tmp) != ICCOA_OK) {
            return ICCOA_ERR_OVERFLOW;
        }
    }
    return json_append_raw(dst, cap, pos, "\"");
}

int iccoa_ble_build_server_info_json(const iccoa_ble_wifi_creds_t *creds,
                                     char *out_json,
                                     size_t out_cap) {
    if (!creds || !out_json || out_cap < 32u) {
        return ICCOA_ERR_INVAL;
    }
    const char *name  = (creds->car_name[0] != '\0') ? creds->car_name : ICCOA_DEFAULT_SHORT_NAME;
    const char *ssid  = creds->ssid;
    const char *psk   = creds->psk;
    /* Samsung S26U skips setBssid() only for empty or "02:00:00:00:00:00"; reject all-zero MAC! */
    const char *bssid = (creds->bssid[0] != '\0' && strcmp(creds->bssid, "00:00:00:00:00:00") != 0)
                        ? creds->bssid
                        : "02:00:00:00:00:00";
    uint16_t freq     = creds->freq_mhz;
    if (freq == 0u && creds->channel > 0u) {
        freq = iccoa_ble_wifi_channel_to_freq(creds->channel);
    }
    if (freq == 0u) {
        freq = 5745u;
    }
    uint16_t port     = creds->port ? creds->port : ICCOA_PORT_AUTH;
    int32_t wifi_type = creds->wifi_type ? creds->wifi_type : ICCOA_BLE_WIFI_TYPE_SOFTAP;

    char num_buf[64];
    size_t pos = 0u;
    out_json[0] = '\0';

    if (json_append_raw(out_json, out_cap, &pos, "{\"name\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, name) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"ssid\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, ssid) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"psk\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, psk) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"mac\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, bssid) != ICCOA_OK) {
        return ICCOA_ERR_OVERFLOW;
    }

    if (creds->ip[0] != '\0') {
        if (json_append_raw(out_json, out_cap, &pos, ",\"ipAddress\":") != ICCOA_OK ||
            json_append_escaped_str(out_json, out_cap, &pos, creds->ip) != ICCOA_OK) {
            return ICCOA_ERR_OVERFLOW;
        }
    }

    /* CRITICAL Samsung S26U alignment:
     *   - "freq" is JSON integer (MHz)
     *   - "port" MUST be a JSON String ("57209") because BluetoothLeService executes
     *     Integer.parseInt(json.getString("port"))!
     *   - "type" is JSON integer (1002 = SoftAP STA, 1001 = P2P) */
    snprintf(num_buf, sizeof(num_buf), ",\"freq\":%u,\"port\":\"%u\",\"type\":%d}",
             (unsigned)freq, (unsigned)port, (int)wifi_type);
    if (json_append_raw(out_json, out_cap, &pos, num_buf) != ICCOA_OK) {
        return ICCOA_ERR_OVERFLOW;
    }

    return (int)pos;
}

/* Minimal, safe JSON object scanner for UnionShare ...9101 Client Info */
static void json_skip_ws(const char *s, size_t len, size_t *pos) {
    while (*pos < len && (s[*pos] == ' ' || s[*pos] == '\t' || s[*pos] == '\r' || s[*pos] == '\n')) {
        (*pos)++;
    }
}

static int json_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int json_read_string(const char *s, size_t len, size_t *pos,
                            char *out, size_t out_cap) {
    if (*pos >= len || s[*pos] != '"') {
        return ICCOA_ERR_PROTO;
    }
    (*pos)++;
    size_t w = 0u;
    while (*pos < len) {
        char c = s[(*pos)++];
        if (c == '"') {
            if (out && out_cap > 0u) {
                out[w] = '\0';
            }
            return ICCOA_OK;
        }
        if (c == '\\') {
            if (*pos >= len) {
                return ICCOA_ERR_PROTO;
            }
            char e = s[(*pos)++];
            char decoded = e;
            if (e == '"' || e == '\\' || e == '/') {
                decoded = e;
            } else if (e == 'n') {
                decoded = '\n';
            } else if (e == 'r') {
                decoded = '\r';
            } else if (e == 't') {
                decoded = '\t';
            } else if (e == 'b') {
                decoded = '\b';
            } else if (e == 'f') {
                decoded = '\f';
            } else if (e == 'u' && (*pos + 4u) <= len) {
                int h0 = json_hex_nibble(s[*pos]);
                int h1 = json_hex_nibble(s[*pos + 1u]);
                int h2 = json_hex_nibble(s[*pos + 2u]);
                int h3 = json_hex_nibble(s[*pos + 3u]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    *pos += 4u;
                    decoded = (cp < 0x80u) ? (char)cp : '?';
                }
            }
            if (out && out_cap > 0u && (w + 1u) < out_cap) {
                out[w++] = decoded;
            }
        } else {
            if (out && out_cap > 0u && (w + 1u) < out_cap) {
                out[w++] = c;
            }
        }
    }
    return ICCOA_ERR_PROTO;
}

static int json_skip_value(const char *s, size_t len, size_t *pos, int depth) {
    if (depth > 16) {
        return ICCOA_ERR_PROTO;
    }
    json_skip_ws(s, len, pos);
    if (*pos >= len) {
        return ICCOA_ERR_PROTO;
    }
    char c = s[*pos];
    if (c == '"') {
        return json_read_string(s, len, pos, NULL, 0u);
    }
    if (c == '{' || c == '[') {
        char open_ch  = c;
        char close_ch = (c == '{') ? '}' : ']';
        (*pos)++;
        int nesting = 1;
        while (*pos < len && nesting > 0) {
            char cur = s[*pos];
            if (cur == '"') {
                if (json_read_string(s, len, pos, NULL, 0u) != ICCOA_OK) {
                    return ICCOA_ERR_PROTO;
                }
                continue;
            }
            if (cur == open_ch) {
                nesting++;
            } else if (cur == close_ch) {
                nesting--;
            }
            (*pos)++;
        }
        return (nesting == 0) ? ICCOA_OK : ICCOA_ERR_PROTO;
    }
    while (*pos < len && s[*pos] != ',' && s[*pos] != '}' && s[*pos] != ']' &&
           s[*pos] != ' ' && s[*pos] != '\t' && s[*pos] != '\r' && s[*pos] != '\n') {
        (*pos)++;
    }
    return ICCOA_OK;
}

static int json_read_int(const char *s, size_t len, size_t *pos, int32_t *out_val) {
    json_skip_ws(s, len, pos);
    if (*pos >= len) {
        return ICCOA_ERR_PROTO;
    }
    char buf[32];
    if (s[*pos] == '"') {
        if (json_read_string(s, len, pos, buf, sizeof(buf)) != ICCOA_OK) {
            return ICCOA_ERR_PROTO;
        }
        *out_val = (int32_t)strtol(buf, NULL, 10);
        return ICCOA_OK;
    }
    size_t start = *pos;
    if (s[*pos] == '-' || s[*pos] == '+') {
        (*pos)++;
    }
    while (*pos < len && isdigit((unsigned char)s[*pos])) {
        (*pos)++;
    }
    size_t n = *pos - start;
    if (n == 0u || n >= sizeof(buf)) {
        return ICCOA_ERR_PROTO;
    }
    memcpy(buf, s + start, n);
    buf[n] = '\0';
    *out_val = (int32_t)strtol(buf, NULL, 10);
    return ICCOA_OK;
}

int iccoa_ble_parse_client_info_json(const char *json,
                                     size_t json_len,
                                     iccoa_ble_client_info_t *out) {
    if (!json || !out || json_len == 0u) {
        return ICCOA_ERR_INVAL;
    }
    memset(out, 0, sizeof(*out));
    out->band = 1;
    out->type = ICCOA_BLE_WIFI_TYPE_SOFTAP;

    size_t pos = 0u;
    json_skip_ws(json, json_len, &pos);
    if (pos >= json_len || json[pos] != '{') {
        return ICCOA_ERR_PROTO;
    }
    pos++;

    bool parsed_any = false;
    while (pos < json_len) {
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len) {
            break;
        }
        if (json[pos] == '}') {
            pos++;
            break;
        }
        if (json[pos] == ',') {
            pos++;
            continue;
        }
        char key[64];
        if (json_read_string(json, json_len, &pos, key, sizeof(key)) != ICCOA_OK) {
            return ICCOA_ERR_PROTO;
        }
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len || json[pos] != ':') {
            return ICCOA_ERR_PROTO;
        }
        pos++;
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len) {
            return ICCOA_ERR_PROTO;
        }

        parsed_any = true;
        if (strcmp(key, "id") == 0 && json[pos] == '"') {
            (void)json_read_string(json, json_len, &pos, out->id, sizeof(out->id));
        } else if (strcmp(key, "model") == 0 && json[pos] == '"') {
            (void)json_read_string(json, json_len, &pos, out->model, sizeof(out->model));
        } else if (strcmp(key, "name") == 0 && json[pos] == '"') {
            (void)json_read_string(json, json_len, &pos, out->name, sizeof(out->name));
        } else if (strcmp(key, "pinCodeOrAuthentication") == 0) {
            if (json[pos] == '"') {
                (void)json_read_string(json, json_len, &pos, out->pin_or_auth, sizeof(out->pin_or_auth));
            } else if (json[pos] == '{') {
                size_t obj_start = pos;
                if (json_skip_value(json, json_len, &pos, 0) != ICCOA_OK) {
                    return ICCOA_ERR_PROTO;
                }
                size_t obj_len = pos - obj_start;
                if (obj_len >= sizeof(out->pin_or_auth)) {
                    obj_len = sizeof(out->pin_or_auth) - 1u;
                    memcpy(out->pin_or_auth, json + obj_start, obj_len);
                    out->pin_or_auth[obj_len - 1u] = '}';
                    out->pin_or_auth[obj_len]      = '\0';
                } else {
                    memcpy(out->pin_or_auth, json + obj_start, obj_len);
                    out->pin_or_auth[obj_len] = '\0';
                }
            } else {
                if (json_skip_value(json, json_len, &pos, 0) != ICCOA_OK) {
                    return ICCOA_ERR_PROTO;
                }
            }
        } else if (strcmp(key, "mac") == 0 && json[pos] == '"') {
            (void)json_read_string(json, json_len, &pos, out->mac, sizeof(out->mac));
        } else if (strcmp(key, "band") == 0) {
            (void)json_read_int(json, json_len, &pos, &out->band);
        } else if (strcmp(key, "type") == 0) {
            (void)json_read_int(json, json_len, &pos, &out->type);
        } else {
            if (json_skip_value(json, json_len, &pos, 0) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        }
    }

    return parsed_any ? ICCOA_OK : ICCOA_ERR_PROTO;
}

/* ============================================================================
 * 3b. Shared BT Hub Client Helpers (touareg_bt_hub.port + UDP JSON Protocol)
 * ============================================================================ */

static bool ble_parse_mac_str(const char *s,
                              uint8_t out_msb[6],
                              uint8_t out_lsb[6],
                              char out_norm[18]) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    unsigned v[6];
    char trail = '\0';
    int matched = sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c",
                         &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &trail);
    if (matched < 6) {
        trail = '\0';
        matched = sscanf(s, "%2x-%2x-%2x-%2x-%2x-%2x%c",
                         &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &trail);
    }
    if (matched < 6) {
        return false;
    }
    if (matched == 7 && trail != ' ' && trail != '\t' && trail != '\r' && trail != '\n') {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFFu) return false;
    }
    /* Reject all-zero placeholder MAC ("00:00:00:00:00:00") so contested/unready Hub cannot pollute bd_addr_lsb */
    if ((v[0] | v[1] | v[2] | v[3] | v[4] | v[5]) == 0u) {
        return false;
    }
    if (out_msb) {
        for (int i = 0; i < 6; i++) out_msb[i] = (uint8_t)v[i];
    }
    if (out_lsb) {
        for (int i = 0; i < 6; i++) out_lsb[i] = (uint8_t)v[5 - i];
    }
    if (out_norm) {
        snprintf(out_norm, 18u, "%02x:%02x:%02x:%02x:%02x:%02x",
                 v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    return true;
}

static bool ble_hub_probe_detail(const char *port_file,
                                 uint64_t now_epoch_sec,
                                 uint32_t ttl_sec,
                                 iccoa_ble_hub_info_t *out,
                                 bool *out_transient_empty) {
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (out_transient_empty) {
        *out_transient_empty = false;
    }
    const char *path = port_file ? port_file : ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE;
    if (path[0] == '\0') {
        return false;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }
    char buf[512];
    size_t got = fread(buf, 1, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[got] = '\0';

    if (got == 0u) {
        /* Possible QNX /tmp RAMFS in-place O_TRUNC write race */
        if (out_transient_empty) *out_transient_empty = true;
        return false;
    }

    bool     has_port   = false;
    bool     has_ts     = false;
    uint16_t port       = 0u;
    int64_t  pid        = 0;
    uint64_t ts         = 0u;
    bool     has_bt_mac = false;
    char     bt_mac[18];
    uint8_t  bt_mac_lsb[6];
    bt_mac[0] = '\0';
    memset(bt_mac_lsb, 0, sizeof(bt_mac_lsb));

    char *p = buf;
    while (*p != '\0') {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
            p = nl + 1;
        } else {
            p += strlen(p);
        }
        size_t llen = strlen(line);
        while (llen > 0u && (line[llen - 1u] == '\r' || line[llen - 1u] == ' ' || line[llen - 1u] == '\t')) {
            line[--llen] = '\0';
        }
        while (*line == ' ' || *line == '\t') line++;
        if (*line == '\0' || *line == '#') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "port") == 0) {
            char *endp = NULL;
            unsigned long v = strtoul(val, &endp, 10);
            if (endp != val && *endp == '\0' && v >= 1ul && v <= 65535ul) {
                port     = (uint16_t)v;
                has_port = true;
            }
        } else if (strcmp(key, "pid") == 0) {
            char *endp = NULL;
            long long v = strtoll(val, &endp, 10);
            if (endp != val && *endp == '\0') {
                pid = (int64_t)v;
            }
        } else if (strcmp(key, "ts") == 0) {
            char *endp = NULL;
            unsigned long long v = strtoull(val, &endp, 10);
            if (endp != val && *endp == '\0' && v > 0ULL) {
                ts     = (uint64_t)v;
                has_ts = true;
            }
        } else if (strcmp(key, "bt_mac") == 0) {
            if (ble_parse_mac_str(val, NULL, bt_mac_lsb, bt_mac)) {
                has_bt_mac = true;
            }
        }
    }

    if (!has_port || !has_ts) {
        if (got < 16u && out_transient_empty) {
            *out_transient_empty = true;
        }
        return false;
    }

    uint64_t now_sec = (now_epoch_sec != 0u) ? now_epoch_sec : (iccoa_time_ms() / 1000ULL);
    uint32_t ttl     = (ttl_sec != 0u) ? ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
    bool fresh = (now_sec >= ts) ? ((now_sec - ts) <= (uint64_t)ttl)
                                 : ((ts - now_sec) <= 2ULL);

    if (out) {
        out->alive        = fresh;
        out->port         = port;
        out->pid          = pid;
        out->ts_epoch_sec = ts;
        out->has_bt_mac   = has_bt_mac;
        if (has_bt_mac) {
            memcpy(out->bt_mac, bt_mac, sizeof(out->bt_mac));
            memcpy(out->bt_mac_lsb, bt_mac_lsb, 6u);
        }
    }
    return fresh;
}

bool iccoa_ble_hub_probe(const char *port_file,
                         uint64_t now_epoch_sec,
                         uint32_t ttl_sec,
                         iccoa_ble_hub_info_t *out) {
    return ble_hub_probe_detail(port_file, now_epoch_sec, ttl_sec, out, NULL);
}

int iccoa_ble_hub_build_sync_json_ex(const iccoa_ble_wifi_creds_t *creds,
                                     const uint8_t car_id_6b[6],
                                     bool has_car_id,
                                     uint16_t reply_port,
                                     bool active,
                                     bool paused,
                                     const char *const *trusted_ids,
                                     size_t trusted_count,
                                     char *out_json,
                                     size_t out_cap) {
    if (!creds || !out_json || out_cap < 64u) {
        return ICCOA_ERR_INVAL;
    }
    const char *car_name = (creds->car_name[0] != '\0') ? creds->car_name : ICCOA_DEFAULT_SHORT_NAME;
    const char *ssid     = creds->ssid;
    const char *psk      = creds->psk;
    const char *wifi_pin = ble_effective_wifi_pin(creds);
    const char *bssid    = (creds->bssid[0] != '\0' && strcmp(creds->bssid, "00:00:00:00:00:00") != 0)
                           ? creds->bssid
                           : "02:00:00:00:00:00";
    const char *ip       = (creds->ip[0] != '\0') ? creds->ip : "10.174.189.1";
    uint16_t port        = creds->port ? creds->port : ICCOA_PORT_AUTH;
    uint16_t freq        = creds->freq_mhz;
    if (freq == 0u && creds->channel > 0u) {
        freq = iccoa_ble_wifi_channel_to_freq(creds->channel);
    }
    if (freq == 0u) {
        freq = 5745u;
    }

    char car_id_hex[13];
    car_id_hex[0] = '\0';
    if (has_car_id && car_id_6b) {
        snprintf(car_id_hex, sizeof(car_id_hex), "%02x%02x%02x%02x%02x%02x",
                 car_id_6b[0], car_id_6b[1], car_id_6b[2],
                 car_id_6b[3], car_id_6b[4], car_id_6b[5]);
    }

    char head[128];
    snprintf(head, sizeof(head),
             "{\"cmd\":\"iccoa_sync\",\"reply_port\":%u,\"active\":%d,\"paused\":%d,\"ssid\":",
             (unsigned)reply_port, active ? 1 : 0, paused ? 1 : 0);

    char mid[64];
    snprintf(mid, sizeof(mid), ",\"port\":\"%u\",\"freq\":%u,\"car_id\":",
             (unsigned)port, (unsigned)freq);

    size_t pos = 0u;
    out_json[0] = '\0';
    if (json_append_raw(out_json, out_cap, &pos, head) != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, ssid) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"psk\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, psk) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"bssid\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, bssid) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"ip\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, ip) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, mid) != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, car_id_hex) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"car_name\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, car_name) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"pin\":") != ICCOA_OK ||
        json_append_escaped_str(out_json, out_cap, &pos, wifi_pin) != ICCOA_OK ||
        json_append_raw(out_json, out_cap, &pos, ",\"trusted_ids\":[") != ICCOA_OK) {
        return ICCOA_ERR_OVERFLOW;
    }

    size_t emitted = 0u;
    if (trusted_ids && trusted_count > 0u) {
        size_t limit = ICCOA_MIN(trusted_count, (size_t)ICCOA_BLE_MAX_TRUSTED_IDS);
        for (size_t i = 0u; i < limit; i++) {
            if (!trusted_ids[i] || trusted_ids[i][0] == '\0') {
                continue;
            }
            if (emitted > 0u) {
                if (json_append_raw(out_json, out_cap, &pos, ",") != ICCOA_OK) {
                    return ICCOA_ERR_OVERFLOW;
                }
            }
            if (json_append_escaped_str(out_json, out_cap, &pos, trusted_ids[i]) != ICCOA_OK) {
                return ICCOA_ERR_OVERFLOW;
            }
            emitted++;
        }
    }

    if (json_append_raw(out_json, out_cap, &pos, "]}") != ICCOA_OK) {
        return ICCOA_ERR_OVERFLOW;
    }
    return (int)pos;
}

int iccoa_ble_hub_build_sync_json(const iccoa_ble_wifi_creds_t *creds,
                                  const uint8_t car_id_6b[6],
                                  bool has_car_id,
                                  uint16_t reply_port,
                                  bool active,
                                  bool paused,
                                  char *out_json,
                                  size_t out_cap) {
    return iccoa_ble_hub_build_sync_json_ex(creds, car_id_6b, has_car_id,
                                            reply_port, active, paused,
                                            NULL, 0u, out_json, out_cap);
}

static int json_read_bool_or_int(const char *s, size_t len, size_t *pos, bool *out_bool) {
    json_skip_ws(s, len, pos);
    if (*pos >= len) {
        return ICCOA_ERR_PROTO;
    }
    if (*pos + 4u <= len && memcmp(s + *pos, "true", 4u) == 0) {
        *pos += 4u;
        if (out_bool) *out_bool = true;
        return ICCOA_OK;
    }
    if (*pos + 5u <= len && memcmp(s + *pos, "false", 5u) == 0) {
        *pos += 5u;
        if (out_bool) *out_bool = false;
        return ICCOA_OK;
    }
    int32_t v = 0;
    int rc = json_read_int(s, len, pos, &v);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (out_bool) *out_bool = (v != 0);
    return ICCOA_OK;
}

int iccoa_ble_hub_parse_event_json(const char *json,
                                   size_t json_len,
                                   char *out_evt, size_t out_evt_cap,
                                   bool *out_ok,
                                   bool *out_ready,
                                   char *out_bt_mac, size_t out_bt_mac_cap,
                                   char *out_pin, size_t out_pin_cap,
                                   char *out_peer_bt_mac, size_t out_peer_bt_mac_cap,
                                   char *out_client_json, size_t out_client_json_cap) {
    if (!json || json_len == 0u) {
        return ICCOA_ERR_INVAL;
    }
    if (out_evt && out_evt_cap > 0u) out_evt[0] = '\0';
    if (out_ok) *out_ok = false;
    if (out_ready) *out_ready = false;
    if (out_bt_mac && out_bt_mac_cap > 0u) out_bt_mac[0] = '\0';
    if (out_pin && out_pin_cap > 0u) out_pin[0] = '\0';
    if (out_peer_bt_mac && out_peer_bt_mac_cap > 0u) out_peer_bt_mac[0] = '\0';
    if (out_client_json && out_client_json_cap > 0u) out_client_json[0] = '\0';

    size_t pos = 0u;
    json_skip_ws(json, json_len, &pos);
    if (pos >= json_len || json[pos] != '{') {
        return ICCOA_ERR_PROTO;
    }
    pos++;

    bool has_evt   = false;
    bool ok_val    = false;
    bool ready_val = false;
    bool has_ready = false;

    while (pos < json_len) {
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len) break;
        if (json[pos] == '}') {
            pos++;
            break;
        }
        if (json[pos] == ',') {
            pos++;
            continue;
        }
        char key[64];
        if (json_read_string(json, json_len, &pos, key, sizeof(key)) != ICCOA_OK) {
            return ICCOA_ERR_PROTO;
        }
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len || json[pos] != ':') {
            return ICCOA_ERR_PROTO;
        }
        pos++;
        json_skip_ws(json, json_len, &pos);
        if (pos >= json_len) {
            return ICCOA_ERR_PROTO;
        }

        if (strcmp(key, "evt") == 0 && json[pos] == '"') {
            if (json_read_string(json, json_len, &pos, out_evt, out_evt_cap) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
            has_evt = true;
        } else if (strcmp(key, "ok") == 0) {
            if (json_read_bool_or_int(json, json_len, &pos, &ok_val) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        } else if (strcmp(key, "ready") == 0) {
            if (json_read_bool_or_int(json, json_len, &pos, &ready_val) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
            has_ready = true;
        } else if (strcmp(key, "bt_mac") == 0 && json[pos] == '"') {
            if (json_read_string(json, json_len, &pos, out_bt_mac, out_bt_mac_cap) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        } else if (strcmp(key, "pin") == 0 && json[pos] == '"') {
            if (json_read_string(json, json_len, &pos, out_pin, out_pin_cap) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        } else if (strcmp(key, "peer_bt_mac") == 0 && json[pos] == '"') {
            if (json_read_string(json, json_len, &pos, out_peer_bt_mac, out_peer_bt_mac_cap) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        } else if (strcmp(key, "client_json") == 0 && json[pos] == '"') {
            if (json_read_string(json, json_len, &pos, out_client_json, out_client_json_cap) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        } else {
            if (json_skip_value(json, json_len, &pos, 0) != ICCOA_OK) {
                return ICCOA_ERR_PROTO;
            }
        }
    }

    if (out_ok) *out_ok = ok_val;
    if (out_ready) *out_ready = has_ready ? ready_val : ok_val;
    return has_evt ? ICCOA_OK : ICCOA_ERR_PROTO;
}

/* ============================================================================
 * 4. Native QNX 6.6 USB-HCI Driver (/lib/libusbdi.so.2, Class 0xE0/0x01/0x01)
 * ============================================================================ */

#if defined(__QNX__) || defined(__QNXNTO__)

#define QNX_BT_EVT_Q_CAP       32u
#define QNX_BT_EVT_MAX_LEN     260u
#define QNX_BT_ACL_Q_CAP       32u
#define QNX_BT_ACL_MAX_LEN     1032u
#define QNX_BT_INTR_URBS       2u
#define QNX_BT_INTR_BUF_SIZE   512u
#define QNX_BT_BULK_RX_URBS    2u
#define QNX_BT_BULK_RX_SIZE    1024u
#define QNX_BT_CTRL_DMA_SIZE   512u
#define QNX_BT_TX_DMA_SIZE     2048u

_Static_assert(ICCOA_BLE_USBD_URB_STATUS_MASK     == (uint32_t)USBD_URB_STATUS_MASK,     "URB mask mismatch");
_Static_assert(ICCOA_BLE_USBD_USB_STATUS_MASK     == (uint32_t)USBD_USB_STATUS_MASK,     "USB mask mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_INPROG       == (uint32_t)USBD_STATUS_INPROG,       "INPROG mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_CMP          == (uint32_t)USBD_STATUS_CMP,          "CMP mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_CMP_ERR      == (uint32_t)USBD_STATUS_CMP_ERR,      "CMP_ERR mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_TIMEOUT      == (uint32_t)USBD_STATUS_TIMEOUT,      "TIMEOUT mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_ABORTED      == (uint32_t)USBD_STATUS_ABORTED,      "ABORTED mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_STALL        == (uint32_t)USBD_STATUS_STALL,        "STALL mismatch");
_Static_assert(ICCOA_BLE_USBD_STATUS_DEV_NOANSWER == (uint32_t)USBD_STATUS_DEV_NOANSWER, "DEV_NOANSWER mismatch");

typedef struct qnx_bt_evt_pkt {
    uint16_t len;
    uint8_t  data[QNX_BT_EVT_MAX_LEN];
} qnx_bt_evt_pkt_t;

typedef struct qnx_bt_acl_pkt {
    uint16_t len;
    uint8_t  data[QNX_BT_ACL_MAX_LEN];
} qnx_bt_acl_pkt_t;

typedef struct qnx_bt_urb_slot {
    struct iccoa_ble_usb *owner;
    struct usbd_urb      *urb;
    uint8_t              *dma_buf;
    size_t                buf_size;
    bool                  in_flight;
    bool                  done;
    int                   st_rc;
    uint32_t              status;
    uint32_t              xfer_len;
} qnx_bt_urb_slot_t;

struct iccoa_ble_usb {
    ble_mutex_t             lock;
    ble_mutex_t             ep0_lock;
    ble_mutex_t             acl_tx_lock;
    ble_cond_t              rx_cond;
    ble_cond_t              tx_cond;
    ble_cond_t              ready_cond;
    ble_cond_t              drain_cond;
    ble_cond_t              detach_cond;

    ble_thread_t            detach_thread;
    bool                    detach_thread_started;

    struct usbd_connection *conn;
    bool                    running;
    bool                    stopping;
    bool                    closing;
    bool                    detach_pending;
    bool                    attached;
    bool                    pending_reattach;
    usbd_device_instance_t  pending_inst;

    struct usbd_device     *dev;
    usbd_device_instance_t  dev_inst;
    struct usbd_pipe       *pipe_ep0;
    struct usbd_pipe       *pipe_intr_in;
    struct usbd_pipe       *pipe_bulk_in;
    struct usbd_pipe       *pipe_bulk_out;

    uint8_t                *ep0_dma;
    qnx_bt_urb_slot_t       acl_tx_slot;
    uint32_t                ep0_inflight;
    uint32_t                acl_tx_inflight;

    qnx_bt_urb_slot_t       intr_slots[QNX_BT_INTR_URBS];
    qnx_bt_urb_slot_t       bulk_rx_slots[QNX_BT_BULK_RX_URBS];
    uint32_t                rx_inflight;

    /* HCI Event stream reassembly & FIFO */
    uint8_t                 evt_reasm[QNX_BT_EVT_MAX_LEN * 2u];
    size_t                  evt_reasm_len;
    qnx_bt_evt_pkt_t        evt_q[QNX_BT_EVT_Q_CAP];
    uint32_t                evt_head;
    uint32_t                evt_tail;
    uint32_t                evt_count;

    /* HCI ACL stream reassembly & FIFO */
    uint8_t                 acl_reasm[QNX_BT_ACL_MAX_LEN * 2u];
    size_t                  acl_reasm_len;
    qnx_bt_acl_pkt_t        acl_q[QNX_BT_ACL_Q_CAP];
    uint32_t                acl_head;
    uint32_t                acl_tail;
    uint32_t                acl_count;

    /* Shared BT Hub guard: refuse usbd_connect/usbd_attach whenever Hub is alive */
    char                    hub_port_file[256];
    uint32_t                hub_ttl_sec;
};

static struct iccoa_ble_usb *g_qnx_ble_usb = NULL;

static bool qnx_bt_urb_is_cmp(int st_rc, uint32_t st, uint32_t xlen, size_t max_len,
                              bool *out_fatal, bool *out_stall) {
    uint32_t urb_st = st & USBD_URB_STATUS_MASK;
    uint32_t usb_st = st & USBD_USB_STATUS_MASK;
    bool is_aborted  = ((urb_st & USBD_STATUS_ABORTED) != 0u);
    bool is_noanswer = ((urb_st & USBD_STATUS_DEV_NOANSWER) != 0u) ||
                       (usb_st == USBD_STATUS_DEV_NOANSWER);
    if (out_fatal) *out_fatal = (is_aborted || is_noanswer);
    if (out_stall) *out_stall = (usb_st == USBD_STATUS_STALL);
    return (st_rc == EOK && urb_st == USBD_STATUS_CMP && usb_st == 0u &&
            xlen > 0u && (size_t)xlen <= max_len);
}

static void qnx_bt_push_evt_locked(struct iccoa_ble_usb *u, const uint8_t *data, size_t len) {
    if (len == 0u || len > QNX_BT_EVT_MAX_LEN) {
        return;
    }
    if (u->evt_count >= QNX_BT_EVT_Q_CAP) {
        /* Drop oldest to avoid deadlock */
        u->evt_head = (u->evt_head + 1u) % QNX_BT_EVT_Q_CAP;
        u->evt_count--;
    }
    qnx_bt_evt_pkt_t *slot = &u->evt_q[u->evt_tail];
    slot->len = (uint16_t)len;
    memcpy(slot->data, data, len);
    u->evt_tail = (u->evt_tail + 1u) % QNX_BT_EVT_Q_CAP;
    u->evt_count++;
    ble_cond_broadcast(&u->rx_cond);
}

static void qnx_bt_feed_evt_bytes_locked(struct iccoa_ble_usb *u, const uint8_t *src, size_t len) {
    if (len > sizeof(u->evt_reasm) - u->evt_reasm_len) {
        u->evt_reasm_len = 0u;
        if (len > sizeof(u->evt_reasm)) {
            return;
        }
    }
    memcpy(u->evt_reasm + u->evt_reasm_len, src, len);
    u->evt_reasm_len += len;

    while (u->evt_reasm_len >= 2u) {
        size_t need = 2u + (size_t)u->evt_reasm[1];
        if (need > QNX_BT_EVT_MAX_LEN) {
            u->evt_reasm_len = 0u;
            break;
        }
        if (u->evt_reasm_len < need) {
            break;
        }
        qnx_bt_push_evt_locked(u, u->evt_reasm, need);
        size_t rem = u->evt_reasm_len - need;
        if (rem > 0u) {
            memmove(u->evt_reasm, u->evt_reasm + need, rem);
        }
        u->evt_reasm_len = rem;
    }
}

static void qnx_bt_push_acl_locked(struct iccoa_ble_usb *u, const uint8_t *data, size_t len) {
    if (len < 4u || len > QNX_BT_ACL_MAX_LEN) {
        return;
    }
    if (u->acl_count >= QNX_BT_ACL_Q_CAP) {
        u->acl_head = (u->acl_head + 1u) % QNX_BT_ACL_Q_CAP;
        u->acl_count--;
    }
    qnx_bt_acl_pkt_t *slot = &u->acl_q[u->acl_tail];
    slot->len = (uint16_t)len;
    memcpy(slot->data, data, len);
    u->acl_tail = (u->acl_tail + 1u) % QNX_BT_ACL_Q_CAP;
    u->acl_count++;
    ble_cond_broadcast(&u->rx_cond);
}

static void qnx_bt_feed_acl_bytes_locked(struct iccoa_ble_usb *u, const uint8_t *src, size_t len) {
    if (len > sizeof(u->acl_reasm) - u->acl_reasm_len) {
        u->acl_reasm_len = 0u;
        if (len > sizeof(u->acl_reasm)) {
            return;
        }
    }
    memcpy(u->acl_reasm + u->acl_reasm_len, src, len);
    u->acl_reasm_len += len;

    while (u->acl_reasm_len >= 4u) {
        size_t need = 4u + (size_t)iccoa_rd_le16(u->acl_reasm + 2u);
        if (need > QNX_BT_ACL_MAX_LEN) {
            u->acl_reasm_len = 0u;
            break;
        }
        if (u->acl_reasm_len < need) {
            break;
        }
        qnx_bt_push_acl_locked(u, u->acl_reasm, need);
        size_t rem = u->acl_reasm_len - need;
        if (rem > 0u) {
            memmove(u->acl_reasm, u->acl_reasm + need, rem);
        }
        u->acl_reasm_len = rem;
    }
}

static void qnx_bt_intr_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl);
static void qnx_bt_bulk_rx_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl);
static void qnx_ble_bulk_tx_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl);

static int qnx_bt_submit_intr_locked(struct iccoa_ble_usb *u, qnx_bt_urb_slot_t *s) {
    if (!u->attached || u->closing || !u->pipe_intr_in) {
        return ICCOA_ERR_IO;
    }
    if (usbd_setup_interrupt(s->urb, URB_DIR_IN | URB_SHORT_XFER_OK,
                             s->dma_buf, (uint32_t)s->buf_size) != EOK) {
        return ICCOA_ERR_IO;
    }
    s->in_flight = true;
    u->rx_inflight++;
    if (usbd_io(s->urb, u->pipe_intr_in, qnx_bt_intr_cb, s, USBD_TIME_INFINITY) != EOK) {
        s->in_flight = false;
        u->rx_inflight--;
        return ICCOA_ERR_IO;
    }
    return ICCOA_OK;
}

static int qnx_bt_submit_bulk_rx_locked(struct iccoa_ble_usb *u, qnx_bt_urb_slot_t *s) {
    if (!u->attached || u->closing || !u->pipe_bulk_in) {
        return ICCOA_ERR_IO;
    }
    if (usbd_setup_bulk(s->urb, URB_DIR_IN | URB_SHORT_XFER_OK,
                        s->dma_buf, (uint32_t)s->buf_size) != EOK) {
        return ICCOA_ERR_IO;
    }
    s->in_flight = true;
    u->rx_inflight++;
    if (usbd_io(s->urb, u->pipe_bulk_in, qnx_bt_bulk_rx_cb, s, USBD_TIME_INFINITY) != EOK) {
        s->in_flight = false;
        u->rx_inflight--;
        return ICCOA_ERR_IO;
    }
    return ICCOA_OK;
}

static void qnx_bt_intr_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl) {
    qnx_bt_urb_slot_t *s = (qnx_bt_urb_slot_t *)hdl;
    if (!s || !s->owner) return;
    struct iccoa_ble_usb *u = s->owner;

    uint32_t st = 0, xlen = 0;
    int st_rc = usbd_urb_status(urb, &st, &xlen);
    bool fatal = false, stall = false;
    bool ok = qnx_bt_urb_is_cmp(st_rc, st, xlen, s->buf_size, &fatal, &stall);
    if (stall && pipe) {
        (void)usbd_reset_pipe(pipe);
    }

    ble_mutex_lock(&u->lock);
    s->in_flight = false;
    if (u->rx_inflight > 0u) u->rx_inflight--;

    if (ok) {
        qnx_bt_feed_evt_bytes_locked(u, s->dma_buf, xlen);
    }
    if (fatal || !u->attached || u->closing) {
        if (fatal && u->attached) {
            u->attached = false;
            u->detach_pending = true;
            ble_cond_broadcast(&u->rx_cond);
            ble_cond_broadcast(&u->tx_cond);
            ble_cond_broadcast(&u->ready_cond);
            ble_cond_broadcast(&u->detach_cond);
        }
        if (u->rx_inflight == 0u) {
            ble_cond_broadcast(&u->drain_cond);
        }
    } else {
        if (qnx_bt_submit_intr_locked(u, s) != ICCOA_OK && u->rx_inflight == 0u) {
            ble_cond_broadcast(&u->drain_cond);
        }
    }
    ble_mutex_unlock(&u->lock);
}

static void qnx_bt_bulk_rx_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl) {
    qnx_bt_urb_slot_t *s = (qnx_bt_urb_slot_t *)hdl;
    if (!s || !s->owner) return;
    struct iccoa_ble_usb *u = s->owner;

    uint32_t st = 0, xlen = 0;
    int st_rc = usbd_urb_status(urb, &st, &xlen);
    bool fatal = false, stall = false;
    bool ok = qnx_bt_urb_is_cmp(st_rc, st, xlen, s->buf_size, &fatal, &stall);
    if (stall && pipe) {
        (void)usbd_reset_pipe(pipe);
    }

    ble_mutex_lock(&u->lock);
    s->in_flight = false;
    if (u->rx_inflight > 0u) u->rx_inflight--;

    if (ok) {
        qnx_bt_feed_acl_bytes_locked(u, s->dma_buf, xlen);
    }
    if (fatal || !u->attached || u->closing) {
        if (fatal && u->attached) {
            u->attached = false;
            u->detach_pending = true;
            ble_cond_broadcast(&u->rx_cond);
            ble_cond_broadcast(&u->tx_cond);
            ble_cond_broadcast(&u->ready_cond);
            ble_cond_broadcast(&u->detach_cond);
        }
        if (u->rx_inflight == 0u) {
            ble_cond_broadcast(&u->drain_cond);
        }
    } else {
        if (qnx_bt_submit_bulk_rx_locked(u, s) != ICCOA_OK && u->rx_inflight == 0u) {
            ble_cond_broadcast(&u->drain_cond);
        }
    }
    ble_mutex_unlock(&u->lock);
}

/* Async Bulk OUT completion callback (QNX 6.6 libusbdi.so.2 non-EP0 MUST NEVER pass func=NULL!).
 * Reads usbd_urb_status() & resets STALL outside u->lock (usbd_urb_status returns EIO on STALL,
 * so STALL is tested on USBD_USB_STATUS_MASK directly, matching iccoa_usb_aoa.c:qnx_tx_urb_cb). */
static void qnx_ble_bulk_tx_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl) {
    qnx_bt_urb_slot_t *slot = (qnx_bt_urb_slot_t *)hdl;
    if (!slot || !slot->owner) {
        return;
    }
    struct iccoa_ble_usb *u = slot->owner;

    uint32_t st = 0u, xlen = 0u;
    int st_rc = usbd_urb_status(urb, &st, &xlen);
    if ((st & USBD_USB_STATUS_MASK) == USBD_STATUS_STALL && pipe) {
        (void)usbd_reset_pipe(pipe);
    }

    ble_mutex_lock(&u->lock);
    slot->st_rc     = st_rc;
    slot->status    = st;
    slot->xfer_len  = xlen;
    slot->in_flight = false;
    slot->done      = true;
    if (u->acl_tx_inflight > 0u) {
        u->acl_tx_inflight--;
    }
    ble_cond_broadcast(&u->tx_cond);
    if (u->acl_tx_inflight == 0u) {
        ble_cond_broadcast(&u->drain_cond);
    }
    ble_mutex_unlock(&u->lock);
}

/* Safe non-eventloop teardown matching OEM /eso/bin/apps/gal order:
 * abort_pipe -> wait drain -> close_pipe -> free urb/dma (ONLY when !in_flight) -> usbd_detach.
 * STRICT: NEVER acquires acl_tx_lock (prevents ABBA deadlock with qnx_hci_send_acl). */
static void qnx_bt_detach_active(struct iccoa_ble_usb *u) {
    ble_mutex_lock(&u->lock);
    while (u->closing) {
        (void)ble_cond_timedwait(&u->drain_cond, &u->lock, 100u);
    }
    if (!u->dev && !u->pipe_ep0 && !u->pipe_intr_in && !u->pipe_bulk_in && !u->pipe_bulk_out &&
        !u->acl_tx_slot.urb && !u->acl_tx_slot.dma_buf) {
        u->detach_pending = false;
        ble_mutex_unlock(&u->lock);
        return;
    }
    u->closing        = true;
    u->detach_pending = false;
    u->attached       = false;
    struct usbd_pipe   *pep0   = u->pipe_ep0;
    struct usbd_pipe   *pintr  = u->pipe_intr_in;
    struct usbd_pipe   *pbin   = u->pipe_bulk_in;
    struct usbd_pipe   *pbout  = u->pipe_bulk_out;
    struct usbd_device *dev    = u->dev;
    ble_cond_broadcast(&u->rx_cond);
    ble_cond_broadcast(&u->tx_cond);
    ble_cond_broadcast(&u->ready_cond);
    ble_mutex_unlock(&u->lock);

    if (pintr) (void)usbd_abort_pipe(pintr);
    if (pbin)  (void)usbd_abort_pipe(pbin);
    if (pbout) (void)usbd_abort_pipe(pbout);
    if (pep0)  (void)usbd_abort_pipe(pep0);

    ble_mutex_lock(&u->lock);
    uint64_t dl = iccoa_monotonic_ms() + 2000u;
    bool reaborted_bout = false;
    while ((u->rx_inflight > 0u || u->ep0_inflight > 0u || u->acl_tx_inflight > 0u) &&
           iccoa_monotonic_ms() < dl) {
        (void)ble_cond_timedwait(&u->drain_cond, &u->lock, 100u);
        /* Close submit/abort race: if send_acl submitted usbd_io right behind the initial
         * abort_pipe(pbout), re-issue abort once outside u->lock while pbout is still open. */
        if (!reaborted_bout && u->acl_tx_inflight > 0u && pbout) {
            reaborted_bout = true;
            ble_mutex_unlock(&u->lock);
            (void)usbd_abort_pipe(pbout);
            ble_mutex_lock(&u->lock);
        }
    }
    u->pipe_ep0      = NULL;
    u->pipe_intr_in  = NULL;
    u->pipe_bulk_in  = NULL;
    u->pipe_bulk_out = NULL;
    u->dev           = NULL;
    ble_mutex_unlock(&u->lock);

    if (pintr) (void)usbd_close_pipe(pintr);
    if (pbin)  (void)usbd_close_pipe(pbin);
    if (pbout) (void)usbd_close_pipe(pbout);
    if (pep0)  (void)usbd_close_pipe(pep0);

    /* Claim & free ONLY non-in-flight URB/DMA buffers (NEVER free an in-flight URB -> zero UAF!) */
    struct usbd_urb *intr_urbs[QNX_BT_INTR_URBS];
    uint8_t         *intr_dmas[QNX_BT_INTR_URBS];
    struct usbd_urb *brx_urbs[QNX_BT_BULK_RX_URBS];
    uint8_t         *brx_dmas[QNX_BT_BULK_RX_URBS];
    struct usbd_urb *tx_urb  = NULL;
    uint8_t         *tx_dma  = NULL;
    uint8_t         *ep0_dma = NULL;

    ble_mutex_lock(&u->lock);
    for (uint32_t i = 0; i < QNX_BT_INTR_URBS; i++) {
        if (!u->intr_slots[i].in_flight) {
            intr_urbs[i]              = u->intr_slots[i].urb;
            intr_dmas[i]              = u->intr_slots[i].dma_buf;
            u->intr_slots[i].urb      = NULL;
            u->intr_slots[i].dma_buf  = NULL;
            u->intr_slots[i].buf_size = 0u;
            u->intr_slots[i].done     = false;
        } else {
            intr_urbs[i] = NULL;
            intr_dmas[i] = NULL;
            ICCOA_LOGE(TAG, "INTR RX slot %u still in_flight after drain - skipping free to prevent UAF",
                       (unsigned)i);
        }
    }
    for (uint32_t i = 0; i < QNX_BT_BULK_RX_URBS; i++) {
        if (!u->bulk_rx_slots[i].in_flight) {
            brx_urbs[i]                  = u->bulk_rx_slots[i].urb;
            brx_dmas[i]                  = u->bulk_rx_slots[i].dma_buf;
            u->bulk_rx_slots[i].urb      = NULL;
            u->bulk_rx_slots[i].dma_buf  = NULL;
            u->bulk_rx_slots[i].buf_size = 0u;
            u->bulk_rx_slots[i].done     = false;
        } else {
            brx_urbs[i] = NULL;
            brx_dmas[i] = NULL;
            ICCOA_LOGE(TAG, "BULK RX slot %u still in_flight after drain - skipping free to prevent UAF",
                       (unsigned)i);
        }
    }
    if (!u->acl_tx_slot.in_flight && u->acl_tx_inflight == 0u) {
        tx_urb                   = u->acl_tx_slot.urb;
        tx_dma                   = u->acl_tx_slot.dma_buf;
        u->acl_tx_slot.urb       = NULL;
        u->acl_tx_slot.dma_buf   = NULL;
        u->acl_tx_slot.buf_size  = 0u;
        u->acl_tx_slot.done      = false;
    } else if (u->acl_tx_slot.urb || u->acl_tx_slot.dma_buf) {
        ICCOA_LOGE(TAG, "ACL TX slot still in_flight after drain (acl_tx_inflight=%u) - skipping free to prevent UAF",
                   (unsigned)u->acl_tx_inflight);
    }
    if (u->ep0_inflight == 0u) {
        ep0_dma    = u->ep0_dma;
        u->ep0_dma = NULL;
    }
    ble_mutex_unlock(&u->lock);

    for (uint32_t i = 0; i < QNX_BT_INTR_URBS; i++) {
        if (intr_urbs[i]) usbd_free_urb(intr_urbs[i]);
        if (intr_dmas[i]) usbd_free(intr_dmas[i]);
    }
    for (uint32_t i = 0; i < QNX_BT_BULK_RX_URBS; i++) {
        if (brx_urbs[i]) usbd_free_urb(brx_urbs[i]);
        if (brx_dmas[i]) usbd_free(brx_dmas[i]);
    }
    if (tx_urb)  usbd_free_urb(tx_urb);
    if (tx_dma)  usbd_free(tx_dma);
    if (ep0_dma) usbd_free(ep0_dma);
    if (dev) {
        (void)usbd_detach(dev);
    }

    ble_mutex_lock(&u->lock);
    u->evt_reasm_len = 0u;
    u->acl_reasm_len = 0u;
    u->evt_head = u->evt_tail = u->evt_count = 0u;
    u->acl_head = u->acl_tail = u->acl_count = 0u;
    u->closing = false;
    ble_cond_broadcast(&u->tx_cond);
    ble_cond_broadcast(&u->drain_cond);
    ble_cond_broadcast(&u->ready_cond);
    ble_mutex_unlock(&u->lock);
    ICCOA_LOGI(TAG, "RTL8761B USB-HCI device detached cleanly");
}

static void qnx_bt_attach_device(struct iccoa_ble_usb *u,
                                 struct usbd_connection *conn,
                                 usbd_device_instance_t *inst);

static void *qnx_bt_detach_thread_fn(void *arg) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)arg;
    for (;;) {
        ble_mutex_lock(&u->lock);
        while (u->running && !u->stopping && !u->detach_pending && !u->pending_reattach) {
            (void)ble_cond_timedwait(&u->detach_cond, &u->lock, 500u);
        }
        bool run    = (u->running && !u->stopping);
        bool do_det = u->detach_pending;
        ble_mutex_unlock(&u->lock);
        if (!run) {
            break;
        }
        if (do_det) {
            qnx_bt_detach_active(u);
        }

        /* Handle rapid hot-replug queued while previous detach was in flight */
        ble_mutex_lock(&u->lock);
        bool do_reattach = (u->running && !u->stopping &&
                            u->pending_reattach &&
                            !u->attached && !u->dev && !u->closing && !u->detach_pending);
        usbd_device_instance_t reattach_inst;
        struct usbd_connection *conn_local = NULL;
        if (do_reattach) {
            reattach_inst       = u->pending_inst;
            conn_local          = u->conn;
            u->pending_reattach = false;
        }
        ble_mutex_unlock(&u->lock);

        if (do_reattach && conn_local) {
            ICCOA_LOGI(TAG, "Executing deferred RTL8761B re-attach (%04x:%04x path=%u devno=%u)",
                       (unsigned)reattach_inst.ident.vendor,
                       (unsigned)reattach_inst.ident.device,
                       (unsigned)reattach_inst.path,
                       (unsigned)reattach_inst.devno);
            qnx_bt_attach_device(u, conn_local, &reattach_inst);
        }
    }
    return NULL;
}

static void qnx_bt_attach_device(struct iccoa_ble_usb *u,
                                 struct usbd_connection *conn,
                                 usbd_device_instance_t *inst) {
    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;

    ble_mutex_lock(&u->lock);
    bool busy = (u->stopping || u->attached || u->dev != NULL || u->closing || u->detach_pending ||
                 u->rx_inflight > 0u || u->ep0_inflight > 0u || u->acl_tx_inflight > 0u ||
                 u->acl_tx_slot.in_flight);
    ble_mutex_unlock(&u->lock);
    if (busy) {
        return;
    }

    struct usbd_device *dev = NULL;
    if (usbd_attach(conn, inst, 0, &dev) != EOK || !dev) {
        ICCOA_LOGW(TAG, "RTL8761B %04x:%04x usbd_attach(iface=0) failed (errno=%d)", vid, pid, errno);
        return;
    }

    struct usbd_desc_node *dev_node = NULL;
    usbd_device_descriptor_t *ddesc = usbd_device_descriptor(dev, &dev_node);
    struct usbd_desc_node *cfg_node = NULL;
    uint8_t cfg_val = (uint8_t)(inst->config ? inst->config : 1u);
    usbd_configuration_descriptor_t *cdesc = usbd_configuration_descriptor(dev, cfg_val, &cfg_node);
    if (!ddesc || !cdesc || !cfg_node) {
        (void)usbd_detach(dev);
        return;
    }

    /* Locate Interface 0 alt 0 matching USB Bluetooth Class 0xE0/0x01/0x01 */
    struct usbd_desc_node *if_node = NULL;
    for (int i = 0; i < 32; i++) {
        struct usbd_desc_node *in = NULL;
        usbd_descriptors_t *d = usbd_parse_descriptors(dev, cfg_node, USB_DESC_INTERFACE, i, &in);
        if (!d) break;
        if (d->interface.bInterfaceNumber == 0u &&
            d->interface.bAlternateSetting == 0u &&
            iccoa_ble_usb_is_bt_hci_interface(d->interface.bInterfaceClass,
                                              d->interface.bInterfaceSubClass,
                                              d->interface.bInterfaceProtocol)) {
            if_node = in;
            break;
        }
    }
    if (!if_node) {
        ICCOA_LOGW(TAG, "Device %04x:%04x lacks 0xE0/0x01/0x01 Interface 0", vid, pid);
        (void)usbd_detach(dev);
        return;
    }

    usbd_descriptors_t *ep_intr_in = NULL;
    usbd_descriptors_t *ep_bulk_in = NULL;
    usbd_descriptors_t *ep_bulk_out = NULL;
    for (int e = 0; e < 16; e++) {
        struct usbd_desc_node *en = NULL;
        usbd_descriptors_t *ed = usbd_parse_descriptors(dev, if_node, USB_DESC_ENDPOINT, e, &en);
        if (!ed) break;
        uint8_t attr = (uint8_t)(ed->endpoint.bmAttributes & 0x03u);
        bool is_in   = (ed->endpoint.bEndpointAddress & USB_ENDPOINT_IN) != 0u;
        if (attr == USB_ATTRIB_INTERRUPT && is_in && !ep_intr_in) {
            ep_intr_in = ed;
        } else if (attr == USB_ATTRIB_BULK && is_in && !ep_bulk_in) {
            ep_bulk_in = ed;
        } else if (attr == USB_ATTRIB_BULK && !is_in && !ep_bulk_out) {
            ep_bulk_out = ed;
        }
    }
    if (!ep_intr_in || !ep_bulk_in || !ep_bulk_out) {
        ICCOA_LOGE(TAG, "RTL8761B %04x:%04x missing HCI endpoints (intr=%p bin=%p bout=%p)",
                   vid, pid, (void *)ep_intr_in, (void *)ep_bulk_in, (void *)ep_bulk_out);
        (void)usbd_detach(dev);
        return;
    }

    /* QNX 6.6 libusbdi.so.2: MUST pass valid ddesc (not NULL) to open EP0! */
    struct usbd_pipe *pep0 = NULL, *pintr = NULL, *pbin = NULL, *pbout = NULL;
    if (usbd_open_pipe(dev, (usbd_descriptors_t *)ddesc, &pep0) != EOK ||
        usbd_open_pipe(dev, ep_intr_in, &pintr) != EOK ||
        usbd_open_pipe(dev, ep_bulk_in, &pbin) != EOK ||
        usbd_open_pipe(dev, ep_bulk_out, &pbout) != EOK) {
        ICCOA_LOGE(TAG, "RTL8761B %04x:%04x usbd_open_pipe failed", vid, pid);
        if (pbout) (void)usbd_close_pipe(pbout);
        if (pbin)  (void)usbd_close_pipe(pbin);
        if (pintr) (void)usbd_close_pipe(pintr);
        if (pep0)  (void)usbd_close_pipe(pep0);
        (void)usbd_detach(dev);
        return;
    }

    ble_mutex_lock(&u->lock);
    if (u->stopping || u->attached || u->dev != NULL || u->closing || u->detach_pending ||
        u->rx_inflight > 0u || u->ep0_inflight > 0u || u->acl_tx_inflight > 0u ||
        u->acl_tx_slot.in_flight) {
        ble_mutex_unlock(&u->lock);
        (void)usbd_close_pipe(pbout);
        (void)usbd_close_pipe(pbin);
        (void)usbd_close_pipe(pintr);
        (void)usbd_close_pipe(pep0);
        (void)usbd_detach(dev);
        return;
    }

    u->dev           = dev;
    u->dev_inst      = *inst;
    u->pipe_ep0      = pep0;
    u->pipe_intr_in  = pintr;
    u->pipe_bulk_in  = pbin;
    u->pipe_bulk_out = pbout;
    if (!u->ep0_dma) {
        u->ep0_dma = (uint8_t *)usbd_alloc(QNX_BT_CTRL_DMA_SIZE);
    }
    u->acl_tx_slot.owner     = u;
    u->acl_tx_slot.buf_size  = QNX_BT_TX_DMA_SIZE;
    u->acl_tx_slot.in_flight = false;
    u->acl_tx_slot.done      = false;
    u->acl_tx_slot.st_rc     = 0;
    u->acl_tx_slot.status    = 0u;
    u->acl_tx_slot.xfer_len  = 0u;
    if (!u->acl_tx_slot.urb) {
        u->acl_tx_slot.urb = usbd_alloc_urb(NULL);
    }
    if (!u->acl_tx_slot.dma_buf) {
        u->acl_tx_slot.dma_buf = (uint8_t *)usbd_alloc(QNX_BT_TX_DMA_SIZE);
    }
    u->evt_reasm_len = 0u;
    u->acl_reasm_len = 0u;
    u->evt_head = u->evt_tail = u->evt_count = 0u;
    u->acl_head = u->acl_tail = u->acl_count = 0u;

    bool alloc_ok = (u->ep0_dma != NULL &&
                     u->acl_tx_slot.urb != NULL &&
                     u->acl_tx_slot.dma_buf != NULL);
    for (uint32_t i = 0; i < QNX_BT_INTR_URBS; i++) {
        u->intr_slots[i].owner     = u;
        u->intr_slots[i].buf_size  = QNX_BT_INTR_BUF_SIZE;
        u->intr_slots[i].in_flight = false;
        u->intr_slots[i].done      = false;
        u->intr_slots[i].st_rc     = 0;
        u->intr_slots[i].status    = 0u;
        u->intr_slots[i].xfer_len  = 0u;
        if (!u->intr_slots[i].urb)     u->intr_slots[i].urb     = usbd_alloc_urb(NULL);
        if (!u->intr_slots[i].dma_buf) u->intr_slots[i].dma_buf = (uint8_t *)usbd_alloc(QNX_BT_INTR_BUF_SIZE);
        if (!u->intr_slots[i].urb || !u->intr_slots[i].dma_buf) alloc_ok = false;
    }
    for (uint32_t i = 0; i < QNX_BT_BULK_RX_URBS; i++) {
        u->bulk_rx_slots[i].owner     = u;
        u->bulk_rx_slots[i].buf_size  = QNX_BT_BULK_RX_SIZE;
        u->bulk_rx_slots[i].in_flight = false;
        u->bulk_rx_slots[i].done      = false;
        u->bulk_rx_slots[i].st_rc     = 0;
        u->bulk_rx_slots[i].status    = 0u;
        u->bulk_rx_slots[i].xfer_len  = 0u;
        if (!u->bulk_rx_slots[i].urb)     u->bulk_rx_slots[i].urb     = usbd_alloc_urb(NULL);
        if (!u->bulk_rx_slots[i].dma_buf) u->bulk_rx_slots[i].dma_buf = (uint8_t *)usbd_alloc(QNX_BT_BULK_RX_SIZE);
        if (!u->bulk_rx_slots[i].urb || !u->bulk_rx_slots[i].dma_buf) alloc_ok = false;
    }

    if (!alloc_ok) {
        for (uint32_t i = 0; i < QNX_BT_INTR_URBS; i++) {
            if (u->intr_slots[i].urb) { usbd_free_urb(u->intr_slots[i].urb); u->intr_slots[i].urb = NULL; }
            if (u->intr_slots[i].dma_buf) { usbd_free(u->intr_slots[i].dma_buf); u->intr_slots[i].dma_buf = NULL; }
            u->intr_slots[i].buf_size = 0u;
        }
        for (uint32_t i = 0; i < QNX_BT_BULK_RX_URBS; i++) {
            if (u->bulk_rx_slots[i].urb) { usbd_free_urb(u->bulk_rx_slots[i].urb); u->bulk_rx_slots[i].urb = NULL; }
            if (u->bulk_rx_slots[i].dma_buf) { usbd_free(u->bulk_rx_slots[i].dma_buf); u->bulk_rx_slots[i].dma_buf = NULL; }
            u->bulk_rx_slots[i].buf_size = 0u;
        }
        if (u->acl_tx_slot.urb) { usbd_free_urb(u->acl_tx_slot.urb); u->acl_tx_slot.urb = NULL; }
        if (u->acl_tx_slot.dma_buf) { usbd_free(u->acl_tx_slot.dma_buf); u->acl_tx_slot.dma_buf = NULL; }
        u->acl_tx_slot.buf_size  = 0u;
        u->acl_tx_slot.in_flight = false;
        u->acl_tx_slot.done      = false;
        if (u->ep0_dma) { usbd_free(u->ep0_dma); u->ep0_dma = NULL; }
        u->dev = NULL;
        u->pipe_ep0 = u->pipe_intr_in = u->pipe_bulk_in = u->pipe_bulk_out = NULL;
        ble_mutex_unlock(&u->lock);
        (void)usbd_close_pipe(pbout);
        (void)usbd_close_pipe(pbin);
        (void)usbd_close_pipe(pintr);
        (void)usbd_close_pipe(pep0);
        (void)usbd_detach(dev);
        return;
    }

    u->attached = true;
    for (uint32_t i = 0; i < QNX_BT_INTR_URBS; i++) {
        (void)qnx_bt_submit_intr_locked(u, &u->intr_slots[i]);
    }
    for (uint32_t i = 0; i < QNX_BT_BULK_RX_URBS; i++) {
        (void)qnx_bt_submit_bulk_rx_locked(u, &u->bulk_rx_slots[i]);
    }
    ble_cond_broadcast(&u->ready_cond);
    ble_mutex_unlock(&u->lock);

    ICCOA_LOGI(TAG, "Attached Realtek BT %04x:%04x (0xE0/0x01/0x01) EP_INTR=0x%02x EP_BIN=0x%02x EP_BOUT=0x%02x",
               vid, pid,
               (unsigned)ep_intr_in->endpoint.bEndpointAddress,
               (unsigned)ep_bulk_in->endpoint.bEndpointAddress,
               (unsigned)ep_bulk_out->endpoint.bEndpointAddress);
}

static void qnx_bt_cb_insertion(struct usbd_connection *conn, usbd_device_instance_t *inst) {
    struct iccoa_ble_usb *u = g_qnx_ble_usb;
    if (!u || !inst) return;

    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;
    if (!iccoa_ble_usb_is_supported_dongle(vid, pid)) {
        return;
    }
    /* Claim ONLY Interface 0 (Primary Bluetooth HCI Controller 0xE0/0x01/0x01; skip SCO Interface 1) */
    if (inst->iface != 0u) {
        return;
    }

    char hub_path[256];
    uint32_t hub_ttl = ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_lock(&u->lock);
    snprintf(hub_path, sizeof(hub_path), "%s", u->hub_port_file);
    hub_ttl = u->hub_ttl_sec ? u->hub_ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_unlock(&u->lock);
    if (hub_path[0] != '\0' && iccoa_ble_hub_probe(hub_path, 0u, hub_ttl, NULL)) {
        ICCOA_LOGI(TAG, "RTL8761B %04x:%04x insertion ignored: BT Hub alive (%s) - zero USB conflict",
                   vid, pid, hub_path);
        return;
    }

    ble_mutex_lock(&u->lock);
    if (u->stopping) {
        ble_mutex_unlock(&u->lock);
        return;
    }
    if (!u->conn && conn) {
        u->conn = conn;
    }
    if (u->closing || u->detach_pending) {
        /* Rapid hot-replug while async detach is still draining: queue for detach_thread! */
        u->pending_reattach = true;
        u->pending_inst     = *inst;
        ble_cond_broadcast(&u->detach_cond);
        ble_mutex_unlock(&u->lock);
        ICCOA_LOGI(TAG, "RTL8761B %04x:%04x inserted during detach -> queued pending_reattach", vid, pid);
        return;
    }
    bool already = (u->attached || u->dev != NULL);
    ble_mutex_unlock(&u->lock);
    if (already) {
        return;
    }

    qnx_bt_attach_device(u, conn, inst);
}

static void qnx_bt_cb_removal(struct usbd_connection *conn, usbd_device_instance_t *inst) {
    (void)conn;
    struct iccoa_ble_usb *u = g_qnx_ble_usb;
    if (!u || !inst) return;

    ble_mutex_lock(&u->lock);
    bool cancelled_pending = false;
    if (u->pending_reattach &&
        u->pending_inst.path == inst->path &&
        u->pending_inst.devno == inst->devno &&
        u->pending_inst.generation == inst->generation) {
        u->pending_reattach = false;
        cancelled_pending   = true;
    }
    bool match = (u->dev != NULL &&
                  u->dev_inst.path == inst->path &&
                  u->dev_inst.devno == inst->devno &&
                  u->dev_inst.generation == inst->generation);
    if (match) {
        u->attached       = false;
        u->detach_pending = true;
        ble_cond_broadcast(&u->rx_cond);
        ble_cond_broadcast(&u->tx_cond);
        ble_cond_broadcast(&u->ready_cond);
        ble_cond_broadcast(&u->detach_cond);
    }
    ble_mutex_unlock(&u->lock);
    if (cancelled_pending) {
        ICCOA_LOGI(TAG, "Cancelled pending RTL8761B re-attach for removed path=%u devno=%u",
                   (unsigned)inst->path, (unsigned)inst->devno);
    }
    if (match) {
        ICCOA_LOGW(TAG, "RTL8761B USB dongle removed (path=%u devno=%u) -> scheduled async detach",
                   (unsigned)inst->path, (unsigned)inst->devno);
    }
}

static int qnx_hci_send_cmd(void *impl, const uint8_t *cmd, size_t len, uint32_t timeout_ms) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    if (!u || !cmd || len < 3u || len > QNX_BT_CTRL_DMA_SIZE) {
        return ICCOA_ERR_INVAL;
    }
    ble_mutex_lock(&u->ep0_lock);
    ble_mutex_lock(&u->lock);
    if (!u->attached || u->closing || !u->pipe_ep0 || !u->ep0_dma) {
        ble_mutex_unlock(&u->lock);
        ble_mutex_unlock(&u->ep0_lock);
        return ICCOA_ERR_USB_UNPLUGGED;
    }
    struct usbd_pipe *ep0 = u->pipe_ep0;
    uint8_t *dma = u->ep0_dma;
    u->ep0_inflight++;
    ble_mutex_unlock(&u->lock);

    memcpy(dma, cmd, len);
    struct usbd_urb *urb = usbd_alloc_urb(NULL);
    int res = ICCOA_ERR_IO;
    if (urb) {
        uint16_t rtype = (uint16_t)(USB_TYPE_CLASS | USB_RECIPIENT_DEVICE); /* 0x20 */
        if (usbd_setup_vendor(urb, URB_DIR_OUT | URB_SHORT_XFER_OK,
                              0u, rtype, 0u, 0u, dma, (uint32_t)len) == EOK) {
            uint32_t to = timeout_ms ? timeout_ms : 2000u;
            int io_rc = usbd_io(urb, ep0, NULL, NULL, to);
            uint32_t st = 0, xlen = 0;
            int st_rc = usbd_urb_status(urb, &st, &xlen);
            if (io_rc == EOK && st_rc == EOK &&
                (st & USBD_URB_STATUS_MASK) == USBD_STATUS_CMP &&
                (st & USBD_USB_STATUS_MASK) == 0u &&
                xlen == (uint32_t)len) {
                res = ICCOA_OK;
            }
        }
        usbd_free_urb(urb);
    } else {
        res = ICCOA_ERR_NOMEM;
    }

    ble_mutex_lock(&u->lock);
    if (u->ep0_inflight > 0u) u->ep0_inflight--;
    if (u->ep0_inflight == 0u) ble_cond_broadcast(&u->drain_cond);
    ble_mutex_unlock(&u->lock);
    ble_mutex_unlock(&u->ep0_lock);
    return res;
}

static int qnx_hci_recv_evt(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    if (!u || !buf || cap == 0u) return ICCOA_ERR_INVAL;

    ble_mutex_lock(&u->lock);
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (u->evt_count == 0u && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (timeout_ms == 0u || now >= dl) break;
        (void)ble_cond_timedwait(&u->rx_cond, &u->lock, (uint32_t)(dl - now));
    }
    if (u->evt_count == 0u) {
        int rc = (!u->attached || u->closing) ? ICCOA_ERR_USB_UNPLUGGED : 0;
        ble_mutex_unlock(&u->lock);
        return rc;
    }
    qnx_bt_evt_pkt_t *slot = &u->evt_q[u->evt_head];
    size_t n = ICCOA_MIN((size_t)slot->len, cap);
    memcpy(buf, slot->data, n);
    u->evt_head = (u->evt_head + 1u) % QNX_BT_EVT_Q_CAP;
    u->evt_count--;
    ble_mutex_unlock(&u->lock);
    return (int)n;
}

static int qnx_hci_send_acl(void *impl, const uint8_t *acl, size_t len, uint32_t timeout_ms) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    if (!u || !acl || len < 4u || len > QNX_BT_TX_DMA_SIZE) {
        return ICCOA_ERR_INVAL;
    }
    uint32_t to = timeout_ms ? timeout_ms : 2000u;

    /* Strict lock order: acl_tx_lock -> u->lock (NEVER hold u->lock across usbd_io/abort/reset;
     * qnx_bt_detach_active NEVER acquires acl_tx_lock -> zero deadlock!). */
    ble_mutex_lock(&u->acl_tx_lock);
    ble_mutex_lock(&u->lock);

    qnx_bt_urb_slot_t *slot = &u->acl_tx_slot;
    uint64_t pre_dl = iccoa_monotonic_ms() + (uint64_t)to;
    while (slot->in_flight && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (now >= pre_dl) {
            break;
        }
        (void)ble_cond_timedwait(&u->tx_cond, &u->lock, (uint32_t)(pre_dl - now));
    }

    if (!u->attached || u->closing || !u->pipe_bulk_out ||
        !slot->urb || !slot->dma_buf || len > slot->buf_size) {
        bool unplugged = (!u->attached || u->closing || !u->pipe_bulk_out);
        ble_mutex_unlock(&u->lock);
        ble_mutex_unlock(&u->acl_tx_lock);
        return unplugged ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_INVAL;
    }
    if (slot->in_flight) {
        ble_mutex_unlock(&u->lock);
        ble_mutex_unlock(&u->acl_tx_lock);
        ICCOA_LOGW(TAG, "ACL TX slot still in_flight before submit (len=%zu timeout=%ums)",
                   len, (unsigned)to);
        return ICCOA_ERR_TIMEOUT;
    }

    struct usbd_pipe *pout = u->pipe_bulk_out;
    struct usbd_urb  *urb  = slot->urb;
    uint8_t          *dma  = slot->dma_buf;

    memcpy(dma, acl, len);
    slot->in_flight = true;
    slot->done      = false;
    slot->st_rc     = -1;
    slot->status    = 0u;
    slot->xfer_len  = 0u;
    u->acl_tx_inflight++;
    ble_mutex_unlock(&u->lock);

    /* QNX 6.6 libusbdi.so.2 non-EP0 Bulk OUT MUST use async callback (NEVER func=NULL!). */
    int setup_rc = usbd_setup_bulk(urb, URB_DIR_OUT | URB_SHORT_XFER_OK, dma, (uint32_t)len);
    if (setup_rc != EOK) {
        ble_mutex_lock(&u->lock);
        if (slot->in_flight) {
            slot->in_flight = false;
            if (u->acl_tx_inflight > 0u) u->acl_tx_inflight--;
        }
        ble_cond_broadcast(&u->tx_cond);
        if (u->acl_tx_inflight == 0u) ble_cond_broadcast(&u->drain_cond);
        ble_mutex_unlock(&u->lock);
        ble_mutex_unlock(&u->acl_tx_lock);
        ICCOA_LOGW(TAG, "ACL TX usbd_setup_bulk failed (len=%zu setup_rc=%d)", len, setup_rc);
        return ICCOA_ERR_IO;
    }

    int io_rc = usbd_io(urb, pout, qnx_ble_bulk_tx_cb, slot, to);
    if (io_rc != EOK) {
        ble_mutex_lock(&u->lock);
        if (slot->in_flight) {
            slot->in_flight = false;
            if (u->acl_tx_inflight > 0u) u->acl_tx_inflight--;
        }
        bool unplugged = (!u->attached || u->closing);
        ble_cond_broadcast(&u->tx_cond);
        if (u->acl_tx_inflight == 0u) ble_cond_broadcast(&u->drain_cond);
        ble_mutex_unlock(&u->lock);
        ble_mutex_unlock(&u->acl_tx_lock);
        ICCOA_LOGW(TAG, "ACL TX usbd_io submit failed (len=%zu io_rc=%d st_rc=-1 st=0x00000000 xlen=0)",
                   len, io_rc);
        return unplugged ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_IO;
    }

    /* Wait for qnx_ble_bulk_tx_cb with guard timeout (to + 500ms so io-usb's own timer fires first) */
    ble_mutex_lock(&u->lock);
    uint64_t guard_dl = iccoa_monotonic_ms() + (uint64_t)to + 500u;
    while (slot->in_flight && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (now >= guard_dl) {
            break;
        }
        (void)ble_cond_timedwait(&u->tx_cond, &u->lock, (uint32_t)(guard_dl - now));
    }

    bool timed_out_guard = false;
    if (slot->in_flight && u->attached && !u->closing && u->pipe_bulk_out == pout) {
        /* Extreme guard timeout: pin acl_tx_inflight around lock-free usbd_abort_pipe(pout)
         * so detach_active cannot close pout concurrently, then briefly await callback reclaim. */
        timed_out_guard = true;
        u->acl_tx_inflight++;
        ble_mutex_unlock(&u->lock);

        (void)usbd_abort_pipe(pout);

        ble_mutex_lock(&u->lock);
        if (u->acl_tx_inflight > 0u) u->acl_tx_inflight--;
        if (u->acl_tx_inflight == 0u) ble_cond_broadcast(&u->drain_cond);

        uint64_t abort_dl = iccoa_monotonic_ms() + 1000u;
        while (slot->in_flight && u->attached && !u->closing) {
            uint64_t now = iccoa_monotonic_ms();
            if (now >= abort_dl) {
                break;
            }
            (void)ble_cond_timedwait(&u->tx_cond, &u->lock, (uint32_t)(abort_dl - now));
        }
    }

    bool     done       = slot->done;
    bool     still_busy = slot->in_flight;
    int      st_rc      = slot->st_rc;
    uint32_t st         = slot->status;
    uint32_t xlen       = slot->xfer_len;
    bool     attached   = u->attached;
    bool     closing    = u->closing;
    ble_mutex_unlock(&u->lock);
    ble_mutex_unlock(&u->acl_tx_lock);

    int res = iccoa_ble_qnx_acl_tx_classify(done, still_busy, attached, closing,
                                            timed_out_guard, st_rc, st, xlen, len,
                                            NULL, NULL);
    if (res != ICCOA_OK) {
        ICCOA_LOGW(TAG, "ACL TX failed (len=%zu io_rc=%d st_rc=%d st=0x%08x xlen=%u done=%d inflight=%d guard_to=%d rc=%d)",
                   len, io_rc, st_rc, (unsigned)st, (unsigned)xlen,
                   done ? 1 : 0, still_busy ? 1 : 0, timed_out_guard ? 1 : 0, res);
    }
    return res;
}

static int qnx_hci_recv_acl(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    if (!u || !buf || cap == 0u) return ICCOA_ERR_INVAL;

    ble_mutex_lock(&u->lock);
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (u->acl_count == 0u && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (timeout_ms == 0u || now >= dl) break;
        (void)ble_cond_timedwait(&u->rx_cond, &u->lock, (uint32_t)(dl - now));
    }
    if (u->acl_count == 0u) {
        int rc = (!u->attached || u->closing) ? ICCOA_ERR_USB_UNPLUGGED : 0;
        ble_mutex_unlock(&u->lock);
        return rc;
    }
    qnx_bt_acl_pkt_t *slot = &u->acl_q[u->acl_head];
    size_t n = ICCOA_MIN((size_t)slot->len, cap);
    memcpy(buf, slot->data, n);
    u->acl_head = (u->acl_head + 1u) % QNX_BT_ACL_Q_CAP;
    u->acl_count--;
    ble_mutex_unlock(&u->lock);
    return (int)n;
}

static bool qnx_hci_is_ready(void *impl) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    return iccoa_ble_usb_is_ready(u);
}

static int qnx_hci_poll_rx(void *impl, uint32_t timeout_ms) {
    struct iccoa_ble_usb *u = (struct iccoa_ble_usb *)impl;
    if (!u) return ICCOA_ERR_INVAL;

    ble_mutex_lock(&u->lock);
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (u->evt_count == 0u && u->acl_count == 0u && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (timeout_ms == 0u || now >= dl) break;
        (void)ble_cond_timedwait(&u->rx_cond, &u->lock, (uint32_t)(dl - now));
    }
    int mask = 0;
    if (u->evt_count > 0u) mask |= ICCOA_HCI_POLL_EVT;
    if (u->acl_count > 0u) mask |= ICCOA_HCI_POLL_ACL;
    if (mask == 0 && (!u->attached || u->closing)) {
        mask = ICCOA_ERR_USB_UNPLUGGED;
    }
    ble_mutex_unlock(&u->lock);
    return mask;
}

static int qnx_hci_acquire(void *impl) {
    return iccoa_ble_usb_start((iccoa_ble_usb_t *)impl);
}

static void qnx_hci_release(void *impl) {
    iccoa_ble_usb_stop((iccoa_ble_usb_t *)impl);
}

static const iccoa_hci_transport_ops_t g_qnx_ble_usb_ops = {
    .send_cmd = qnx_hci_send_cmd,
    .recv_evt = qnx_hci_recv_evt,
    .send_acl = qnx_hci_send_acl,
    .recv_acl = qnx_hci_recv_acl,
    .is_ready = qnx_hci_is_ready,
    .poll_rx  = qnx_hci_poll_rx,
    .acquire  = qnx_hci_acquire,
    .release  = qnx_hci_release
};

iccoa_ble_usb_t *iccoa_ble_usb_create(void) {
    iccoa_ble_usb_t *u = (iccoa_ble_usb_t *)calloc(1, sizeof(*u));
    if (!u) return NULL;
    ble_mutex_init(&u->lock);
    ble_mutex_init(&u->ep0_lock);
    ble_mutex_init(&u->acl_tx_lock);
    ble_cond_init(&u->rx_cond);
    ble_cond_init(&u->tx_cond);
    ble_cond_init(&u->ready_cond);
    ble_cond_init(&u->drain_cond);
    ble_cond_init(&u->detach_cond);
    snprintf(u->hub_port_file, sizeof(u->hub_port_file), "%s",
             ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE);
    u->hub_ttl_sec = ICCOA_BLE_BT_HUB_TTL_SEC;
    return u;
}

void iccoa_ble_usb_set_hub_port_file(iccoa_ble_usb_t *usb,
                                     const char *port_file,
                                     uint32_t ttl_sec) {
    if (!usb) return;
    ble_mutex_lock(&usb->lock);
    if (port_file) {
        snprintf(usb->hub_port_file, sizeof(usb->hub_port_file), "%s", port_file);
    } else {
        usb->hub_port_file[0] = '\0';
    }
    usb->hub_ttl_sec = ttl_sec ? ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_unlock(&usb->lock);
}

void iccoa_ble_usb_destroy(iccoa_ble_usb_t *usb) {
    if (!usb) return;
    iccoa_ble_usb_stop(usb);
    ble_cond_destroy(&usb->detach_cond);
    ble_cond_destroy(&usb->drain_cond);
    ble_cond_destroy(&usb->ready_cond);
    ble_cond_destroy(&usb->tx_cond);
    ble_cond_destroy(&usb->rx_cond);
    ble_mutex_destroy(&usb->acl_tx_lock);
    ble_mutex_destroy(&usb->ep0_lock);
    ble_mutex_destroy(&usb->lock);
    free(usb);
}

int iccoa_ble_usb_start(iccoa_ble_usb_t *usb) {
    if (!usb) return ICCOA_ERR_INVAL;
    if (usb->running) return ICCOA_OK;

    char hub_path[256];
    uint32_t hub_ttl = ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_lock(&usb->lock);
    snprintf(hub_path, sizeof(hub_path), "%s", usb->hub_port_file);
    hub_ttl = usb->hub_ttl_sec ? usb->hub_ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_unlock(&usb->lock);
    if (hub_path[0] != '\0' && iccoa_ble_hub_probe(hub_path, 0u, hub_ttl, NULL)) {
        ICCOA_LOGI(TAG, "Deferring QNX usbd_connect for RTL8761B: BT Hub alive (%s)", hub_path);
        return ICCOA_ERR_AGAIN;
    }

    /* Kernel-level filter: ONLY Realtek VID 0x0BDA ever triggers callbacks! */
    static usbd_device_ident_t ident = {
        ICCOA_BLE_USB_VID_REALTEK,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD
    };
    static usbd_funcs_t funcs = {
        _USBDI_NFUNCS,
        qnx_bt_cb_insertion,
        qnx_bt_cb_removal,
        NULL
    };

    usbd_connect_parm_t parm;
    memset(&parm, 0, sizeof(parm));
    parm.path         = ICCOA_BLE_USB_STACK_PATH;
    parm.vusb         = USB_VERSION;
    parm.vusbd        = USBD_VERSION;
    parm.flags        = 0;
    parm.ident        = &ident;
    parm.funcs        = &funcs;
    parm.connect_wait = USBD_CONNECT_WAIT;
    parm.evtprio      = 15;

    ble_mutex_lock(&usb->lock);
    usb->stopping         = false;
    usb->detach_pending   = false;
    usb->pending_reattach = false;
    ble_mutex_unlock(&usb->lock);

    g_qnx_ble_usb = usb;
    int rc = usbd_connect(&parm, &usb->conn);
    if (rc != EOK || !usb->conn) {
        g_qnx_ble_usb = NULL;
        ICCOA_LOGE(TAG, "usbd_connect(%s) for RTL8761B failed: rc=%d", ICCOA_BLE_USB_STACK_PATH, rc);
        return ICCOA_ERR_IO;
    }

    ble_mutex_lock(&usb->lock);
    usb->running = true;
    ble_mutex_unlock(&usb->lock);

    if (pthread_create(&usb->detach_thread, NULL, qnx_bt_detach_thread_fn, usb) != 0) {
        ble_mutex_lock(&usb->lock);
        usb->running = false;
        usb->stopping = true;
        ble_mutex_unlock(&usb->lock);
        (void)usbd_disconnect(usb->conn);
        usb->conn = NULL;
        g_qnx_ble_usb = NULL;
        return ICCOA_ERR_IO;
    }
    usb->detach_thread_started = true;
    ICCOA_LOGI(TAG, "Connected to QNX %s watching Realtek RTL8761B (0BDA:8771/A725/877B/B85B)",
               ICCOA_BLE_USB_STACK_PATH);
    return ICCOA_OK;
}

void iccoa_ble_usb_stop(iccoa_ble_usb_t *usb) {
    if (!usb || (!usb->running && !usb->conn && !usb->detach_thread_started)) return;

    ble_mutex_lock(&usb->lock);
    usb->stopping         = true;
    usb->running          = false;
    usb->pending_reattach = false;
    ble_cond_broadcast(&usb->detach_cond);
    ble_cond_broadcast(&usb->rx_cond);
    ble_cond_broadcast(&usb->tx_cond);
    ble_cond_broadcast(&usb->ready_cond);
    ble_mutex_unlock(&usb->lock);

    if (usb->detach_thread_started) {
        (void)pthread_join(usb->detach_thread, NULL);
        usb->detach_thread_started = false;
    }
    qnx_bt_detach_active(usb);
    if (usb->conn) {
        (void)usbd_disconnect(usb->conn);
        usb->conn = NULL;
    }
    if (g_qnx_ble_usb == usb) {
        g_qnx_ble_usb = NULL;
    }
}

bool iccoa_ble_usb_is_ready(const iccoa_ble_usb_t *usb) {
    if (!usb) return false;
    iccoa_ble_usb_t *mu = (iccoa_ble_usb_t *)usb;
    ble_mutex_lock(&mu->lock);
    bool r = mu->attached && !mu->closing && !mu->detach_pending;
    ble_mutex_unlock(&mu->lock);
    return r;
}

int iccoa_ble_usb_wait_ready(iccoa_ble_usb_t *usb, uint32_t timeout_ms) {
    if (!usb) return ICCOA_ERR_INVAL;
    ble_mutex_lock(&usb->lock);
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (!usb->attached && usb->running && !usb->stopping) {
        uint64_t now = iccoa_monotonic_ms();
        if (timeout_ms > 0u && now >= dl) break;
        uint32_t w = (timeout_ms == 0u) ? 500u : (uint32_t)ICCOA_MIN(500u, dl - now);
        (void)ble_cond_timedwait(&usb->ready_cond, &usb->lock, w);
    }
    int rc = usb->attached ? ICCOA_OK : (usb->running ? ICCOA_ERR_TIMEOUT : ICCOA_ERR_IO);
    ble_mutex_unlock(&usb->lock);
    return rc;
}

iccoa_hci_transport_t iccoa_ble_usb_as_transport(iccoa_ble_usb_t *usb) {
    iccoa_hci_transport_t t;
    t.ops  = &g_qnx_ble_usb_ops;
    t.impl = usb;
    return t;
}

#else /* Host stub on non-QNX platforms (Windows/Linux tests inject mock transport) */

struct iccoa_ble_usb {
    bool     running;
    char     hub_port_file[256];
    uint32_t hub_ttl_sec;
};

static int stub_hci_send_cmd(void *impl, const uint8_t *cmd, size_t len, uint32_t to) {
    (void)impl; (void)cmd; (void)len; (void)to;
    return ICCOA_ERR_UNSUPPORTED;
}
static int stub_hci_recv_evt(void *impl, uint8_t *buf, size_t cap, uint32_t to) {
    (void)impl; (void)buf; (void)cap; (void)to;
    return ICCOA_ERR_UNSUPPORTED;
}
static int stub_hci_send_acl(void *impl, const uint8_t *acl, size_t len, uint32_t to) {
    (void)impl; (void)acl; (void)len; (void)to;
    return ICCOA_ERR_UNSUPPORTED;
}
static int stub_hci_recv_acl(void *impl, uint8_t *buf, size_t cap, uint32_t to) {
    (void)impl; (void)buf; (void)cap; (void)to;
    return ICCOA_ERR_UNSUPPORTED;
}
static bool stub_hci_is_ready(void *impl) {
    (void)impl;
    return false;
}
static int stub_hci_acquire(void *impl) {
    return iccoa_ble_usb_start((iccoa_ble_usb_t *)impl);
}
static void stub_hci_release(void *impl) {
    iccoa_ble_usb_stop((iccoa_ble_usb_t *)impl);
}

static const iccoa_hci_transport_ops_t g_stub_ble_usb_ops = {
    .send_cmd = stub_hci_send_cmd,
    .recv_evt = stub_hci_recv_evt,
    .send_acl = stub_hci_send_acl,
    .recv_acl = stub_hci_recv_acl,
    .is_ready = stub_hci_is_ready,
    .poll_rx  = NULL,
    .acquire  = stub_hci_acquire,
    .release  = stub_hci_release
};

iccoa_ble_usb_t *iccoa_ble_usb_create(void) {
    iccoa_ble_usb_t *u = (iccoa_ble_usb_t *)calloc(1, sizeof(iccoa_ble_usb_t));
    if (!u) return NULL;
    snprintf(u->hub_port_file, sizeof(u->hub_port_file), "%s",
             ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE);
    u->hub_ttl_sec = ICCOA_BLE_BT_HUB_TTL_SEC;
    return u;
}
void iccoa_ble_usb_set_hub_port_file(iccoa_ble_usb_t *usb,
                                     const char *port_file,
                                     uint32_t ttl_sec) {
    if (!usb) return;
    if (port_file) {
        snprintf(usb->hub_port_file, sizeof(usb->hub_port_file), "%s", port_file);
    } else {
        usb->hub_port_file[0] = '\0';
    }
    usb->hub_ttl_sec = ttl_sec ? ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
}
void iccoa_ble_usb_destroy(iccoa_ble_usb_t *usb) { free(usb); }
int iccoa_ble_usb_start(iccoa_ble_usb_t *usb) {
    if (!usb) return ICCOA_ERR_INVAL;
    if (usb->hub_port_file[0] != '\0' &&
        iccoa_ble_hub_probe(usb->hub_port_file, 0u, usb->hub_ttl_sec, NULL)) {
        return ICCOA_ERR_AGAIN;
    }
    usb->running = true;
    return ICCOA_OK;
}
void iccoa_ble_usb_stop(iccoa_ble_usb_t *usb) {
    if (usb) usb->running = false;
}
bool iccoa_ble_usb_is_ready(const iccoa_ble_usb_t *usb) {
    (void)usb;
    return false;
}
int iccoa_ble_usb_wait_ready(iccoa_ble_usb_t *usb, uint32_t timeout_ms) {
    (void)usb; (void)timeout_ms;
    return ICCOA_ERR_UNSUPPORTED;
}
iccoa_hci_transport_t iccoa_ble_usb_as_transport(iccoa_ble_usb_t *usb) {
    iccoa_hci_transport_t t;
    t.ops  = &g_stub_ble_usb_ops;
    t.impl = usb;
    return t;
}

#endif /* __QNX__ || __QNXNTO__ */

/* ============================================================================
 * 5. GATT UUID Definitions (Little-Endian Wire Format per BT Core Spec)
 * ============================================================================ */

/* UnionShare Service:        2abcc850-9935-4f8a-ba84-123456789100 */
static const uint8_t k_uuid_union_svc[16] = {
    0x00, 0x91, 0x78, 0x56, 0x34, 0x12, 0x84, 0xBA,
    0x8A, 0x4F, 0x35, 0x99, 0x50, 0xC8, 0xBC, 0x2A
};

/* UnionShare Client Info RX: 2abcc850-9935-4f8a-ba84-123456789101 (Write) */
static const uint8_t k_uuid_union_rx[16] = {
    0x01, 0x91, 0x78, 0x56, 0x34, 0x12, 0x84, 0xBA,
    0x8A, 0x4F, 0x35, 0x99, 0x50, 0xC8, 0xBC, 0x2A
};

/* UnionShare Server Info TX: 2abcc850-9935-4f8a-ba84-123456789102 (Notify/Read) */
static const uint8_t k_uuid_union_tx[16] = {
    0x02, 0x91, 0x78, 0x56, 0x34, 0x12, 0x84, 0xBA,
    0x8A, 0x4F, 0x35, 0x99, 0x50, 0xC8, 0xBC, 0x2A
};

/* Standard 16-bit SIG UUIDs */
#define UUID16_PRIMARY_SVC     0x2800u
#define UUID16_CHAR_DECL       0x2803u
#define UUID16_CCCD            0x2902u
#define UUID16_GAP_SVC         0x1800u
#define UUID16_GATT_SVC        0x1801u
#define UUID16_DEV_NAME        0x2A00u
#define UUID16_APPEARANCE      0x2A01u
#define UUID16_SVC_CHANGED     0x2A05u

/* ATT Error Codes */
#define ATT_ERR_INVALID_HANDLE     0x01u
#define ATT_ERR_READ_NOT_PERM      0x02u
#define ATT_ERR_WRITE_NOT_PERM     0x03u
#define ATT_ERR_INVALID_PDU        0x04u
#define ATT_ERR_REQ_NOT_SUPPORTED  0x06u
#define ATT_ERR_INVALID_OFFSET     0x07u
#define ATT_ERR_ATTR_NOT_FOUND     0x0Au
#define ATT_ERR_INVALID_ATTR_LEN   0x0Du
#define ATT_ERR_UNLIKELY           0x0Eu

/* ============================================================================
 * 6. BLE HCI Engine Internal State
 * ============================================================================ */

#define BLE_DEFERRED_EVT_Q_CAP 32u

typedef struct ble_deferred_evt {
    uint16_t len;
    uint8_t  data[260];
} ble_deferred_evt_t;

struct iccoa_ble_hci {
    iccoa_hci_transport_t    transport;
    iccoa_ble_hci_config_t   cfg;
    iccoa_ble_hci_callbacks_t cbs;
    iccoa_ble_hci_stats_t    stats;

    /* Strict lock order (never invert): adv_lock -> cmd_lock -> state_lock */
    ble_mutex_t              adv_lock;
    ble_mutex_t              cmd_lock;
    ble_mutex_t              state_lock;

    bool                     shutting_down;
    bool                     adv_dirty;
    uint8_t                  adv_serial;

    /* Background worker thread */
    ble_thread_t             worker_thread;
    bool                     worker_running;
    bool                     worker_stop_req;

    /* Deferred non-matching HCI Events received during sync command / ACL flow-control wait */
    ble_deferred_evt_t       deferred_evts[BLE_DEFERRED_EVT_Q_CAP];
    uint32_t                 def_head;
    uint32_t                 def_tail;
    uint32_t                 def_count;

    /* Active BLE connection + HCI LE ACL credit flow control + L2CAP RX reassembly + ATT state */
    bool                     connected;
    uint16_t                 conn_handle;
    uint16_t                 att_mtu;
    uint16_t                 controller_acl_mtu;
    uint16_t                 le_acl_max_pkts;
    uint16_t                 br_acl_mtu;
    uint16_t                 br_acl_max_pkts;
    uint32_t                 le_acl_inflight;
    bool                     union_ntf_pending_ack;
    uint32_t                 union_ntf_frags;
    uint16_t                 gatt_sc_cccd;
    uint16_t                 union_cccd;
    bool                     union_pin_verified;

    uint8_t                  l2cap_rx_buf[ICCOA_BLE_MAX_L2CAP_PDU];
    uint16_t                 l2cap_rx_cid;
    uint16_t                 l2cap_rx_expected;
    uint16_t                 l2cap_rx_got;
    bool                     l2cap_rx_active;

    /* Prepare Write buffer for long writes on ...9101 (when MTU == 23) */
    uint8_t                  prep_buf[ICCOA_BLE_MAX_JSON_LEN];
    uint16_t                 prep_handle;
    uint16_t                 prep_len;
    bool                     prep_active;

    /* Trusted paired peer device_ids from peers.bin (v2.0.7 PIN-less fast reconnect) */
    char                     trusted_ids[ICCOA_BLE_MAX_TRUSTED_IDS][ICCOA_BLE_TRUSTED_ID_MAX_LEN];
    size_t                   trusted_id_count;

    /* Shared BT Hub proxy client state (v2.0.1) */
    bool                     has_bd_addr;
    bool                     transport_acquired;
    uint64_t                 last_acquire_fail_ms;
    ble_sock_t               hub_sock;
    uint16_t                 hub_port;
    uint16_t                 hub_reply_port;
    bool                     hub_sync_dirty;
    uint64_t                 last_hub_probe_ms;
    uint64_t                 last_hub_sync_ms;
    uint64_t                 last_hub_file_ok_ms;
    uint64_t                 last_hub_ack_ms;
};

static inline uint16_t ble_effective_le_acl_window(uint16_t le_acl_max_pkts) {
    uint16_t max_pkts = le_acl_max_pkts ? le_acl_max_pkts : ICCOA_BLE_ACL_DEFAULT_MAX_PKTS;
    uint16_t eff_win  = (max_pkts < ICCOA_BLE_LE_ACL_TX_WINDOW) ? max_pkts : ICCOA_BLE_LE_ACL_TX_WINDOW;
    return eff_win ? eff_win : 1u;
}

static void ble_reset_session_queues_locked(iccoa_ble_hci_t *ctx) {
    ctx->def_head          = 0u;
    ctx->def_tail          = 0u;
    ctx->def_count         = 0u;
    ctx->connected         = false;
    ctx->conn_handle       = 0xFFFFu;
    ctx->att_mtu           = ICCOA_BLE_ATT_DEFAULT_MTU;
    ctx->le_acl_inflight   = 0u;
    ctx->union_ntf_pending_ack = false;
    ctx->union_ntf_frags       = 0u;
    ctx->gatt_sc_cccd      = 0u;
    ctx->union_cccd        = 0u;
    ctx->union_pin_verified = false;
    ctx->l2cap_rx_active   = false;
    ctx->l2cap_rx_cid      = 0u;
    ctx->l2cap_rx_expected = 0u;
    ctx->l2cap_rx_got      = 0u;
    ctx->prep_active       = false;
    ctx->prep_handle       = 0u;
    ctx->prep_len          = 0u;
    ctx->stats.connected       = false;
    ctx->stats.conn_handle     = 0xFFFFu;
    ctx->stats.att_mtu         = ICCOA_BLE_ATT_DEFAULT_MTU;
    ctx->stats.le_acl_inflight = 0u;
    ctx->stats.union_cccd      = 0u;
    ctx->stats.adv_enabled     = false;
}

/* Process HCI Number_Of_Completed_Packets (0x13) event strictly per BT Core Spec Vol 2 Part E §7.7.19.
 * Safe to invoke while holding cmd_lock or no locks (acquires ONLY state_lock -> zero inversion). */
static void ble_handle_num_comp_pkts(iccoa_ble_hci_t *ctx, const uint8_t *evt, size_t len) {
    iccoa_hci_ncp_entry_t entries[32];
    int n_handles = iccoa_hci_parse_num_comp_pkts(evt, len, entries, ICCOA_ARRAY_LEN(entries));
    if (n_handles < 0) {
        ICCOA_LOGW(TAG, "Malformed HCI Number_Of_Completed_Packets (0x13) event (len=%u)", (unsigned)len);
        return;
    }

    const uint8_t *params = evt + 2u;
    uint32_t returned_le = 0u;
    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.acl_ncp_evts_rx++;
    for (int i = 0; i < n_handles; i++) {
        uint16_t hdl;
        uint16_t cnt;
        if ((size_t)i < ICCOA_ARRAY_LEN(entries)) {
            hdl = entries[i].handle;
            cnt = entries[i].completed;
        } else {
            hdl = (uint16_t)(iccoa_rd_le16(params + 1u + 2u * (size_t)i) & 0x0FFFu);
            cnt = iccoa_rd_le16(params + 1u + 2u * (size_t)n_handles + 2u * (size_t)i);
        }
        if (ctx->connected && hdl == ctx->conn_handle) {
            returned_le += (uint32_t)cnt;
            ctx->stats.acl_ncp_pkts_comp += (uint64_t)cnt;
            if (ctx->le_acl_inflight >= (uint32_t)cnt) {
                ctx->le_acl_inflight -= (uint32_t)cnt;
            } else {
                ctx->le_acl_inflight = 0u;
            }
        }
    }
    ctx->stats.le_acl_inflight = ctx->le_acl_inflight;
    uint32_t rem_inflight = ctx->le_acl_inflight;
    uint16_t max_pkts     = ctx->le_acl_max_pkts;
    bool     ntf_acked    = false;
    uint32_t acked_frags  = 0u;
    if (returned_le > 0u && ctx->connected && ctx->le_acl_inflight == 0u && ctx->union_ntf_pending_ack) {
        ntf_acked                  = true;
        acked_frags                = ctx->union_ntf_frags;
        ctx->union_ntf_pending_ack = false;
        ctx->union_ntf_frags       = 0u;
        ctx->stats.union_notifies_acked++;
    }
    ble_mutex_unlock(&ctx->state_lock);

    if (returned_le > 0u) {
        ICCOA_LOGT(TAG, "HCI Num_Comp_Pkts (0x13): n=%d returned=%u inflight=%u/%u",
                   n_handles, (unsigned)returned_le, (unsigned)rem_inflight, (unsigned)max_pkts);
    }
    if (ntf_acked) {
        ICCOA_LOGI(TAG, "UnionShare ...9102 Notify ACKed by controller (frags=%u completed, inflight=0)",
                   (unsigned)acked_frags);
    }
}

/* Process HCI Data_Buffer_Overflow (0x1A) event. Acquires ONLY state_lock. */
static void ble_handle_data_buf_overflow(iccoa_ble_hci_t *ctx, const uint8_t *evt, size_t len) {
    uint8_t link_type = (len >= 3u) ? evt[2] : 0xFFu;
    uint32_t inflight = 0u;
    uint16_t max_pkts = 0u;
    uint64_t total_ovf = 0u;
    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.data_buf_overflows++;
    inflight  = ctx->le_acl_inflight;
    max_pkts  = ctx->le_acl_max_pkts;
    total_ovf = ctx->stats.data_buf_overflows;
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGE(TAG, "HCI Data_Buffer_Overflow (0x1A): link_type=0x%02x (%s) le_inflight=%u/%u total=%llu",
               (unsigned)link_type,
               (link_type == 0x01u) ? "ACL" : ((link_type == 0x00u) ? "SCO" : "unknown"),
               (unsigned)inflight, (unsigned)max_pkts, (unsigned long long)total_ovf);
}

static void ble_defer_evt_locked(iccoa_ble_hci_t *ctx, const uint8_t *evt, size_t len) {
    if (len == 0u || len > sizeof(ctx->deferred_evts[0].data)) {
        return;
    }
    if (ctx->def_count >= BLE_DEFERRED_EVT_Q_CAP) {
        ctx->def_head = (ctx->def_head + 1u) % BLE_DEFERRED_EVT_Q_CAP;
        ctx->def_count--;
    }
    ble_deferred_evt_t *slot = &ctx->deferred_evts[ctx->def_tail];
    slot->len = (uint16_t)len;
    memcpy(slot->data, evt, len);
    ctx->def_tail = (ctx->def_tail + 1u) % BLE_DEFERRED_EVT_Q_CAP;
    ctx->def_count++;
}

static size_t ble_pop_deferred_evt(iccoa_ble_hci_t *ctx, uint8_t *out, size_t cap) {
    size_t n = 0u;
    ble_mutex_lock(&ctx->state_lock);
    if (ctx->def_count > 0u) {
        ble_deferred_evt_t *slot = &ctx->deferred_evts[ctx->def_head];
        n = ICCOA_MIN((size_t)slot->len, cap);
        memcpy(out, slot->data, n);
        ctx->def_head = (ctx->def_head + 1u) % BLE_DEFERRED_EVT_Q_CAP;
        ctx->def_count--;
    }
    ble_mutex_unlock(&ctx->state_lock);
    return n;
}

/* Synchronous HCI Command -> wait matching Command Complete (0x0E) or Command Status (0x0F).
 * Caller must NOT hold state_lock (acquires cmd_lock internally). */
static int hci_cmd_sync(iccoa_ble_hci_t *ctx,
                        uint16_t opcode,
                        const uint8_t *params, uint8_t param_len,
                        uint8_t *out_rsp, size_t *out_rsp_len,
                        uint8_t *out_status) {
    if (!ctx || !ctx->transport.ops || !ctx->transport.ops->send_cmd || !ctx->transport.ops->recv_evt) {
        return ICCOA_ERR_INVAL;
    }
    uint8_t cmd_buf[258];
    iccoa_wr_le16(cmd_buf, opcode);
    cmd_buf[2] = param_len;
    if (param_len > 0u && params) {
        memcpy(cmd_buf + 3u, params, param_len);
    }

    uint32_t to_ms = ctx->cfg.cmd_timeout_ms ? ctx->cfg.cmd_timeout_ms : 2000u;

    ble_mutex_lock(&ctx->cmd_lock);
    int rc = ctx->transport.ops->send_cmd(ctx->transport.impl, cmd_buf, (size_t)param_len + 3u, to_ms);
    if (rc != ICCOA_OK) {
        ble_mutex_unlock(&ctx->cmd_lock);
        return rc;
    }
    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.hci_cmds_sent++;
    ble_mutex_unlock(&ctx->state_lock);

    uint64_t deadline = iccoa_monotonic_ms() + (uint64_t)to_ms;
    uint8_t evt[260];
    int wait_rc = ICCOA_ERR_TIMEOUT;

    for (;;) {
        uint64_t now = iccoa_monotonic_ms();
        uint32_t rem = (now < deadline) ? (uint32_t)(deadline - now) : 0u;
        int n = ctx->transport.ops->recv_evt(ctx->transport.impl, evt, sizeof(evt),
                                             rem > 0u ? rem : 1u);
        if (n < 0) {
            wait_rc = n;
            break;
        }
        if (n == 0) {
            if (iccoa_monotonic_ms() >= deadline) {
                wait_rc = ICCOA_ERR_TIMEOUT;
                break;
            }
            continue;
        }

        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.hci_evts_rx++;
        ble_mutex_unlock(&ctx->state_lock);

        if (n >= 5 && evt[0] == ICCOA_HCI_EVT_CMD_COMPLETE) {
            uint16_t rsp_op = iccoa_rd_le16(evt + 3u);
            if (rsp_op == opcode) {
                size_t ret_len = (size_t)n - 5u;
                uint8_t st = (ret_len >= 1u) ? evt[5] : 0xFFu;
                if (out_status) *out_status = st;
                if (out_rsp && out_rsp_len) {
                    size_t copy_n = ICCOA_MIN(ret_len, *out_rsp_len);
                    if (copy_n > 0u) memcpy(out_rsp, evt + 5u, copy_n);
                    *out_rsp_len = ret_len;
                }
                wait_rc = (st == 0x00u) ? ICCOA_OK : ICCOA_ERR_PROTO;
                break;
            }
        } else if (n >= 6 && evt[0] == ICCOA_HCI_EVT_CMD_STATUS) {
            uint16_t rsp_op = iccoa_rd_le16(evt + 4u);
            if (rsp_op == opcode) {
                uint8_t st = evt[2];
                if (out_status) *out_status = st;
                if (out_rsp_len) *out_rsp_len = 0u;
                wait_rc = (st == 0x00u) ? ICCOA_OK : ICCOA_ERR_PROTO;
                break;
            }
        }

        /* Handle 0x13 (credit return) and 0x1A (overflow alert) immediately in-place
         * (safe under cmd_lock -> state_lock order); defer all other events cleanly. */
        if (evt[0] == ICCOA_HCI_EVT_NUM_COMP_PKTS) {
            ble_handle_num_comp_pkts(ctx, evt, (size_t)n);
        } else if (evt[0] == ICCOA_HCI_EVT_DATA_BUF_OVERFLOW) {
            ble_handle_data_buf_overflow(ctx, evt, (size_t)n);
        } else {
            ble_mutex_lock(&ctx->state_lock);
            ble_defer_evt_locked(ctx, evt, (size_t)n);
            ble_mutex_unlock(&ctx->state_lock);
        }
    }

    ble_mutex_unlock(&ctx->cmd_lock);
    return wait_rc;
}

/* ============================================================================
 * 7. Realtek RTL8761B Firmware Loading (External Override -> Embedded Fallback)
 * ============================================================================ */

static int ble_read_optional_file(const char *path, size_t max_bytes,
                                  uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0u;
    if (!path || path[0] == '\0') {
        return ICCOA_ERR_NOT_FOUND;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return ICCOA_ERR_NOT_FOUND;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return ICCOA_ERR_IO;
    }
    long sz = ftell(fp);
    if (sz <= 0 || (size_t)sz > max_bytes) {
        fclose(fp);
        return ICCOA_ERR_OVERFLOW;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return ICCOA_ERR_NOMEM;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free(buf);
        return ICCOA_ERR_IO;
    }
    *out_buf = buf;
    *out_len = got;
    return ICCOA_OK;
}

static int ble_rtl8761b_download_epatch(iccoa_ble_hci_t *ctx) {
    /* Step 1: RTL_Read_ROM_Version (0xFC6D) */
    uint8_t rom_rsp[8];
    size_t rom_rsp_len = sizeof(rom_rsp);
    uint8_t st = 0;
    uint8_t rom_ver = 0u;
    int rc = hci_cmd_sync(ctx, ICCOA_RTL_HCI_OP_READ_ROM_VER, NULL, 0u,
                          rom_rsp, &rom_rsp_len, &st);
    if (rc == ICCOA_OK && rom_rsp_len >= 2u) {
        rom_ver = rom_rsp[1];
    } else {
        ICCOA_LOGW(TAG, "RTL_Read_ROM_Version(0xFC6D) rc=%d st=0x%02x; falling back to rom_ver=0",
                   rc, (unsigned)st);
        rom_ver = 0u;
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.rom_version = rom_ver;
    ble_mutex_unlock(&ctx->state_lock);

    /* Step 2: Load firmware image (prefer runtime override file if valid, else embedded header) */
    uint8_t *ext_fw = NULL;
    size_t ext_fw_len = 0u;
    const uint8_t *fw_ptr = iccoa_rtl8761b_fw_data;
    size_t fw_len = sizeof(iccoa_rtl8761b_fw_data);
    bool used_ext = false;

    if (ble_read_optional_file(ctx->cfg.fw_override_path, 256u * 1024u,
                               &ext_fw, &ext_fw_len) == ICCOA_OK) {
        iccoa_rtl_epatch_info_t probe_info;
        if (iccoa_rtl_epatch_select_patch(ext_fw, ext_fw_len, rom_ver, &probe_info) == ICCOA_OK) {
            fw_ptr = ext_fw;
            fw_len = ext_fw_len;
            used_ext = true;
            ICCOA_LOGI(TAG, "Using external RTL8761B EPATCH override: %s (%u B, fw_ver=0x%08x)",
                       ctx->cfg.fw_override_path, (unsigned)ext_fw_len,
                       (unsigned)probe_info.fw_version);
        } else {
            ICCOA_LOGW(TAG, "External override %s invalid for rom_ver=%u; using embedded firmware",
                       ctx->cfg.fw_override_path, (unsigned)rom_ver);
            free(ext_fw);
            ext_fw = NULL;
        }
    }

    /* Optional RTL8761B config blob (not required for USB 0BDA:8771 per Linux btrtl & Rtkfilter.inf) */
    uint8_t *ext_cfg = NULL;
    size_t ext_cfg_len = 0u;
    (void)ble_read_optional_file(ctx->cfg.cfg_override_path, 4096u, &ext_cfg, &ext_cfg_len);

    uint8_t *dl_buf = NULL;
    size_t dl_len = 0u;
    uint32_t fw_ver = 0u;
    rc = iccoa_rtl_epatch_build_payload(fw_ptr, fw_len, rom_ver, ext_cfg, ext_cfg_len,
                                        &dl_buf, &dl_len, &fw_ver);
    free(ext_fw);
    free(ext_cfg);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "Failed to build Realtek EPATCH payload for rom_ver=%u (rc=%d)",
                   (unsigned)rom_ver, rc);
        return rc;
    }

    /* Step 3: Fragment into 252B chunks & send via HCI 0xFC20 (index 0..127, wrap 0x80->0x01, tail | 0x80) */
    uint32_t frag_num = (uint32_t)(dl_len / ICCOA_RTL_FRAG_LEN) + 1u;
    ICCOA_LOGI(TAG, "Downloading RTL8761B EPATCH (rom_ver=%u chip_id=%u fw_ver=0x%08x payload=%uB frags=%u ext=%d)",
               (unsigned)rom_ver, (unsigned)(rom_ver + 1u), (unsigned)fw_ver,
               (unsigned)dl_len, (unsigned)frag_num, used_ext ? 1 : 0);

    size_t offset = 0u;
    uint8_t idx = 0u;
    uint8_t pkt[1u + ICCOA_RTL_FRAG_LEN];
    for (uint32_t i = 0; i < frag_num; i++) {
        bool is_last = ((i + 1u) == frag_num);
        size_t chunk_len = is_last ? (dl_len % ICCOA_RTL_FRAG_LEN) : ICCOA_RTL_FRAG_LEN;
        uint8_t pkt_idx = is_last ? (uint8_t)(idx | 0x80u) : idx;

        pkt[0] = pkt_idx;
        if (chunk_len > 0u) {
            memcpy(pkt + 1u, dl_buf + offset, chunk_len);
        }

        uint8_t dl_rsp[8];
        size_t dl_rsp_len = sizeof(dl_rsp);
        st = 0;
        rc = hci_cmd_sync(ctx, ICCOA_RTL_HCI_OP_DOWNLOAD, pkt, (uint8_t)(1u + chunk_len),
                          dl_rsp, &dl_rsp_len, &st);
        if (rc != ICCOA_OK) {
            ICCOA_LOGE(TAG, "RTL8761B 0xFC20 frag %u/%u (idx=0x%02x len=%u) failed: rc=%d st=0x%02x",
                       (unsigned)(i + 1u), (unsigned)frag_num, (unsigned)pkt_idx,
                       (unsigned)chunk_len, rc, (unsigned)st);
            free(dl_buf);
            return rc;
        }
        offset += chunk_len;
        idx++;
        if (idx == 0x80u) {
            idx = 0x01u; /* Never re-send 0x00 mid-download (0x00 resets ROM loader) */
        }
    }
    free(dl_buf);

    /* Step 4: Verify firmware activation via HCI_Read_Local_Version_Info (0x1001) */
    uint8_t ver_rsp[16];
    size_t ver_len = sizeof(ver_rsp);
    uint16_t new_lmp_subver = ICCOA_RTL_LMP_SUBVER_8761_ROM;
    for (int attempt = 0; attempt < 3; attempt++) {
        ver_len = sizeof(ver_rsp);
        st = 0;
        rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_READ_LOCAL_VER, NULL, 0u, ver_rsp, &ver_len, &st);
        if (rc == ICCOA_OK && ver_len >= 9u) {
            new_lmp_subver = iccoa_rd_le16(ver_rsp + 7u);
            if (new_lmp_subver != ICCOA_RTL_LMP_SUBVER_8761_ROM) {
                break;
            }
        }
        iccoa_sleep_ms(30u);
    }

    if (rc != ICCOA_OK || new_lmp_subver == ICCOA_RTL_LMP_SUBVER_8761_ROM) {
        ICCOA_LOGE(TAG, "RTL8761B EPATCH verify failed: lmp_subver stayed 0x%04x (rc=%d)",
                   (unsigned)new_lmp_subver, rc);
        return ICCOA_ERR_PROTO;
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.fw_patched_this_boot  = true;
    ctx->stats.fw_used_external_file = used_ext;
    ctx->stats.fw_frags_sent         = frag_num;
    ctx->stats.lmp_subver_active     = new_lmp_subver;
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "RTL8761B EPATCH active! LMP subver 0x8761 -> 0x%04x (%u frags)",
               (unsigned)new_lmp_subver, (unsigned)frag_num);

    /* Clean controller state on newly booted RAM firmware (RAM patch persists across HCI_Reset) */
    (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_RESET, NULL, 0u, NULL, NULL, &st);
    return ICCOA_OK;
}

/* ============================================================================
 * 8. Advertising Program & Enable/Disable Helpers
 * ============================================================================ */

static int ble_hci_set_adv_enable_hw(iccoa_ble_hci_t *ctx, bool enable) {
    uint8_t p = enable ? 0x01u : 0x00u;
    uint8_t st = 0;
    int rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_SET_ADV_ENABLE, &p, 1u, NULL, NULL, &st);
    /* Benign: disabling when already disabled often returns 0x0C (Command Disallowed) */
    if (!enable && rc == ICCOA_ERR_PROTO && st == 0x0Cu) {
        rc = ICCOA_OK;
    }
    if (rc == ICCOA_OK) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.adv_enabled = enable;
        ble_mutex_unlock(&ctx->state_lock);
    }
    return rc;
}

static int ble_hci_program_adv_payloads(iccoa_ble_hci_t *ctx) {
    iccoa_ble_hci_config_t cfg_snap;
    uint8_t car_id[6];
    uint8_t serial;
    int8_t tx_pwr;

    ble_mutex_lock(&ctx->state_lock);
    cfg_snap = ctx->cfg;
    memcpy(car_id, ctx->stats.active_car_id, 6u);
    serial = ctx->adv_serial;
    tx_pwr = ctx->stats.adv_tx_power_dbm;
    ble_mutex_unlock(&ctx->state_lock);

    /* 1. LE_Set_Advertising_Parameters (0x2006) */
    uint8_t adv_params[15];
    memset(adv_params, 0, sizeof(adv_params));
    iccoa_wr_le16(adv_params + 0u, cfg_snap.adv_interval_min ? cfg_snap.adv_interval_min : 0x00A0u);
    iccoa_wr_le16(adv_params + 2u, cfg_snap.adv_interval_max ? cfg_snap.adv_interval_max : 0x0140u);
    adv_params[4]  = 0x00u; /* ADV_IND (connectable undirected) */
    adv_params[5]  = 0x00u; /* Own_Address_Type = Public */
    adv_params[6]  = 0x00u; /* Peer_Address_Type = Public */
    adv_params[13] = 0x07u; /* All 3 primary advertising channels (37/38/39) */
    adv_params[14] = 0x00u; /* Allow scan/connect from any */

    uint8_t st = 0;
    int rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_SET_ADV_PARAMS, adv_params, 15u, NULL, NULL, &st);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "LE_Set_Adv_Params failed: rc=%d st=0x%02x", rc, (unsigned)st);
        return rc;
    }

    /* 2. LE_Set_Advertising_Data (0x2008): 1B len + 31B zero-padded payload */
    uint8_t adv_cmd[32];
    memset(adv_cmd, 0, sizeof(adv_cmd));
    uint8_t adv_len = 0u;
    rc = iccoa_ble_build_adv_data(&cfg_snap, car_id, serial, adv_cmd + 1u, &adv_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    adv_cmd[0] = adv_len;
    rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_SET_ADV_DATA, adv_cmd, 32u, NULL, NULL, &st);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "LE_Set_Adv_Data failed: rc=%d st=0x%02x", rc, (unsigned)st);
        return rc;
    }

    /* 3. LE_Set_Scan_Response_Data (0x2009): 1B len + 31B zero-padded payload */
    uint8_t sr_cmd[32];
    memset(sr_cmd, 0, sizeof(sr_cmd));
    uint8_t sr_len = 0u;
    rc = iccoa_ble_build_scan_rsp_data(cfg_snap.wifi.car_name, tx_pwr, sr_cmd + 1u, &sr_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    sr_cmd[0] = sr_len;
    rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_SET_SCAN_RSP, sr_cmd, 32u, NULL, NULL, &st);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "LE_Set_Scan_Rsp_Data failed: rc=%d st=0x%02x", rc, (unsigned)st);
        return rc;
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->adv_dirty = false;
    ctx->stats.adv_serial = serial;
    ble_mutex_unlock(&ctx->state_lock);
    return ICCOA_OK;
}

/* ============================================================================
 * 9. L2CAP Fragmented ACL TX & ATT/GATT UnionShare Server
 * ============================================================================ */

static int ble_send_l2cap_pdu_ex(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                                 uint16_t cid, const uint8_t *pdu, size_t pdu_len,
                                 uint32_t *out_frags, uint32_t *out_ncp_waits) {
    if (out_frags) {
        *out_frags = 0u;
    }
    if (out_ncp_waits) {
        *out_ncp_waits = 0u;
    }
    if (!ctx || !ctx->transport.ops || !ctx->transport.ops->send_acl) {
        return ICCOA_ERR_INVAL;
    }
    if (pdu_len > ICCOA_BLE_MAX_L2CAP_PDU) {
        return ICCOA_ERR_OVERFLOW;
    }

    uint8_t l2cap[4u + ICCOA_BLE_MAX_L2CAP_PDU];
    iccoa_wr_le16(l2cap + 0u, (uint16_t)pdu_len);
    iccoa_wr_le16(l2cap + 2u, cid);
    if (pdu_len > 0u) {
        memcpy(l2cap + 4u, pdu, pdu_len);
    }
    size_t total = 4u + pdu_len;

    ble_mutex_lock(&ctx->state_lock);
    uint16_t acl_mtu = ctx->controller_acl_mtu ? ctx->controller_acl_mtu : 27u;
    ble_mutex_unlock(&ctx->state_lock);
    if (acl_mtu > 1020u) {
        acl_mtu = 1020u;
    }

    uint8_t acl_pkt[4u + 1024u];
    size_t off = 0u;
    uint32_t frags_sent = 0u;
    uint32_t ncp_waits  = 0u;

    while (off < total) {
        size_t chunk = ICCOA_MIN(total - off, (size_t)acl_mtu);
        /* BT Core Spec Vol 4 Part E 5.4.2: LE Host->Controller first frag uses PB=0b00, cont uses PB=0b01 */
        uint16_t pb = (off == 0u) ? 0x0000u : 0x1000u;
        uint16_t hflags = (uint16_t)((conn_handle & 0x0FFFu) | pb);
        iccoa_wr_le16(acl_pkt + 0u, hflags);
        iccoa_wr_le16(acl_pkt + 2u, (uint16_t)chunk);
        memcpy(acl_pkt + 4u, l2cap + off, chunk);

        /* 1. Enforce conservative LE ACL TX credit window (eff_win = min(le_pkts, 2), >=1) and
         *    atomically reserve one credit under state_lock BEFORE calling send_acl().
         *    Prevents RTL8761B multi-fragment burst drops/overflows (paces 6-frag ...9102 as 2+2+2 via 0x13)
         *    and eliminates credit leaks when concurrent 0x13 NCP completes before send_acl() returns. */
        bool     credit_reserved = false;
        bool     counted_wait    = false;
        bool     has_wait_dl     = false;
        uint64_t wait_dl         = 0u;
        while (!credit_reserved) {
            ble_mutex_lock(&ctx->state_lock);
            bool     conn_ok  = (ctx->connected && ctx->conn_handle == conn_handle && !ctx->shutting_down);
            uint32_t inflight = ctx->le_acl_inflight;
            uint16_t eff_win  = ble_effective_le_acl_window(ctx->le_acl_max_pkts);
            if (conn_ok && inflight < (uint32_t)eff_win) {
                ctx->le_acl_inflight++;
                ctx->stats.le_acl_inflight = ctx->le_acl_inflight;
                credit_reserved = true;
            } else if (conn_ok && !counted_wait && ctx->transport.ops->recv_evt) {
                ctx->stats.acl_flow_waits++;
                counted_wait = true;
                ncp_waits++;
            }
            ble_mutex_unlock(&ctx->state_lock);

            if (!conn_ok) {
                ICCOA_LOGW(TAG, "LE ACL TX aborted: connection 0x%04x no longer active (off=%u/%u frags=%u)",
                           (unsigned)conn_handle, (unsigned)off, (unsigned)total, (unsigned)frags_sent);
                if (out_frags) *out_frags = frags_sent;
                if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                return ICCOA_ERR_IO;
            }
            if (credit_reserved) {
                break;
            }
            if (!ctx->transport.ops->recv_evt) {
                if (out_frags) *out_frags = frags_sent;
                if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                return ICCOA_ERR_TIMEOUT;
            }

            uint64_t now = iccoa_monotonic_ms();
            if (!has_wait_dl) {
                wait_dl     = now + (uint64_t)ICCOA_BLE_ACL_FLOW_WAIT_MAX_MS;
                has_wait_dl = true;
            }
            if (now >= wait_dl) {
                ICCOA_LOGW(TAG, "LE ACL flow-control timeout after %ums (hdl=0x%04x inflight=%u/%u off=%u/%u)",
                           (unsigned)ICCOA_BLE_ACL_FLOW_WAIT_MAX_MS, (unsigned)conn_handle,
                           (unsigned)inflight, (unsigned)eff_win,
                           (unsigned)off, (unsigned)total);
                if (out_frags) *out_frags = frags_sent;
                if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                return ICCOA_ERR_TIMEOUT;
            }
            uint32_t rem   = (uint32_t)(wait_dl - now);
            uint32_t slice = ICCOA_MIN(rem, 20u);

            uint8_t evt[260];
            /* Strictly preserve lock order: acquire cmd_lock ONLY around recv_evt(),
             * never while holding state_lock or adv_lock. */
            ble_mutex_lock(&ctx->cmd_lock);
            int en = ctx->transport.ops->recv_evt(ctx->transport.impl, evt, sizeof(evt), slice);
            ble_mutex_unlock(&ctx->cmd_lock);

            if (en < 0) {
                if (out_frags) *out_frags = frags_sent;
                if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                return en;
            }
            if (en == 0) {
                ble_mutex_lock(&ctx->state_lock);
                bool     still_conn = (ctx->connected && ctx->conn_handle == conn_handle && !ctx->shutting_down);
                uint16_t cur_win    = ble_effective_le_acl_window(ctx->le_acl_max_pkts);
                bool     has_credit = (ctx->le_acl_inflight < (uint32_t)cur_win);
                ble_mutex_unlock(&ctx->state_lock);
                if (!still_conn) {
                    if (out_frags) *out_frags = frags_sent;
                    if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                    return ICCOA_ERR_IO;
                }
                if (!has_credit && slice > 0u && iccoa_monotonic_ms() == now) {
                    iccoa_sleep_ms(1u);
                }
                continue;
            }

            ble_mutex_lock(&ctx->state_lock);
            ctx->stats.hci_evts_rx++;
            ble_mutex_unlock(&ctx->state_lock);

            uint8_t ec = evt[0];
            if (ec == ICCOA_HCI_EVT_NUM_COMP_PKTS) {
                ble_handle_num_comp_pkts(ctx, evt, (size_t)en);
            } else if (ec == ICCOA_HCI_EVT_DATA_BUF_OVERFLOW) {
                ble_handle_data_buf_overflow(ctx, evt, (size_t)en);
            } else if (ec == ICCOA_HCI_EVT_DISCONN_COMPLETE && en >= 6) {
                uint8_t  dst  = evt[2];
                uint16_t dhdl = (uint16_t)(iccoa_rd_le16(evt + 3u) & 0x0FFFu);
                uint8_t  drsn = evt[5];
                /* Defer 0x05 so main loop executes full disconnect state teardown + callback + adv resume. */
                ble_mutex_lock(&ctx->state_lock);
                ble_defer_evt_locked(ctx, evt, (size_t)en);
                ble_mutex_unlock(&ctx->state_lock);
                if (dst == 0x00u && dhdl == conn_handle) {
                    ICCOA_LOGW(TAG, "LE ACL TX aborted: Disconnection_Complete (hdl=0x%04x reason=0x%02x) during flow wait (frags=%u)",
                               (unsigned)dhdl, (unsigned)drsn, (unsigned)frags_sent);
                    if (out_frags) *out_frags = frags_sent;
                    if (out_ncp_waits) *out_ncp_waits = ncp_waits;
                    return ICCOA_ERR_IO;
                }
            } else {
                /* All other non-0x13 events -> bounded deferred_evts queue (zero drop, zero recursion). */
                ble_mutex_lock(&ctx->state_lock);
                ble_defer_evt_locked(ctx, evt, (size_t)en);
                ble_mutex_unlock(&ctx->state_lock);
            }
        }

        int rc = ctx->transport.ops->send_acl(ctx->transport.impl, acl_pkt, 4u + chunk, 2000u);
        if (rc != ICCOA_OK) {
            ble_mutex_lock(&ctx->state_lock);
            if (ctx->connected && ctx->conn_handle == conn_handle && ctx->le_acl_inflight > 0u) {
                ctx->le_acl_inflight--;
                ctx->stats.le_acl_inflight = ctx->le_acl_inflight;
            }
            ble_mutex_unlock(&ctx->state_lock);
            ICCOA_LOGW(TAG, "HCI ACL TX failed (hdl=0x%04x off=%u/%u chunk=%u rc=%d)",
                       (unsigned)conn_handle, (unsigned)off, (unsigned)total,
                       (unsigned)chunk, rc);
            if (out_frags) *out_frags = frags_sent;
            if (out_ncp_waits) *out_ncp_waits = ncp_waits;
            return rc;
        }
        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.acl_pkts_tx++;
        ble_mutex_unlock(&ctx->state_lock);
        off += chunk;
        frags_sent++;
    }
    if (out_frags) {
        *out_frags = frags_sent;
    }
    if (out_ncp_waits) {
        *out_ncp_waits = ncp_waits;
    }
    return ICCOA_OK;
}

static int ble_send_l2cap_pdu(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                              uint16_t cid, const uint8_t *pdu, size_t pdu_len) {
    return ble_send_l2cap_pdu_ex(ctx, conn_handle, cid, pdu, pdu_len, NULL, NULL);
}

static int att_send_error(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                          uint8_t req_op, uint16_t handle, uint8_t err_code) {
    uint8_t rsp[5];
    rsp[0] = ICCOA_ATT_OP_ERROR_RSP;
    rsp[1] = req_op;
    iccoa_wr_le16(rsp + 2u, handle);
    rsp[4] = err_code;
    return ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, sizeof(rsp));
}

/* Snapshot dynamic attribute value for ATT Read/ReadByType/ReadByGroupType */
typedef struct att_attr_meta {
    uint16_t handle;
    uint16_t group_end;   /* For Primary Service (0x2800), else handle */
    uint8_t  uuid_len;    /* 2 or 16 */
    uint8_t  uuid[16];
    bool     readable;
    bool     writable;
} att_attr_meta_t;

static size_t att_get_attr_table(att_attr_meta_t out[15]) {
    memset(out, 0, sizeof(att_attr_meta_t) * 15u);
    size_t n = 0u;

    /* Helper macro for 16-bit UUID attributes */
#define ADD_ATTR16(hdl, gend, u16, rd, wr) do { \
        out[n].handle    = (hdl); \
        out[n].group_end = (gend); \
        out[n].uuid_len  = 2u; \
        iccoa_wr_le16(out[n].uuid, (u16)); \
        out[n].readable  = (rd); \
        out[n].writable  = (wr); \
        n++; \
    } while (0)

#define ADD_ATTR128(hdl, gend, u128, rd, wr) do { \
        out[n].handle    = (hdl); \
        out[n].group_end = (gend); \
        out[n].uuid_len  = 16u; \
        memcpy(out[n].uuid, (u128), 16u); \
        out[n].readable  = (rd); \
        out[n].writable  = (wr); \
        n++; \
    } while (0)

    /* 1. GAP Service (0x1800), handles 0x0001..0x0005 */
    ADD_ATTR16(ICCOA_BLE_HDL_GAP_SVC,         0x0005u, UUID16_PRIMARY_SVC, true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GAP_NAME_DECL,   0x0002u, UUID16_CHAR_DECL,   true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GAP_NAME_VAL,    0x0003u, UUID16_DEV_NAME,    true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GAP_APPEAR_DECL, 0x0004u, UUID16_CHAR_DECL,   true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GAP_APPEAR_VAL,  0x0005u, UUID16_APPEARANCE,  true,  false);

    /* 2. GATT Service (0x1801), handles 0x0006..0x0009 */
    ADD_ATTR16(ICCOA_BLE_HDL_GATT_SVC,        0x0009u, UUID16_PRIMARY_SVC, true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GATT_SC_DECL,    0x0007u, UUID16_CHAR_DECL,   true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GATT_SC_VAL,     0x0008u, UUID16_SVC_CHANGED, true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_GATT_SC_CCCD,    0x0009u, UUID16_CCCD,        true,  true);

    /* 3. UnionShare Service (...9100), handles 0x000A..0x000F */
    ADD_ATTR16(ICCOA_BLE_HDL_UNION_SVC,       0x000Fu, UUID16_PRIMARY_SVC, true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_UNION_RX_DECL,   0x000Bu, UUID16_CHAR_DECL,   true,  false);
    ADD_ATTR128(ICCOA_BLE_HDL_UNION_RX_VAL,   0x000Cu, k_uuid_union_rx,    false, true);
    ADD_ATTR16(ICCOA_BLE_HDL_UNION_TX_DECL,   0x000Du, UUID16_CHAR_DECL,   true,  false);
    ADD_ATTR128(ICCOA_BLE_HDL_UNION_TX_VAL,   0x000Eu, k_uuid_union_tx,    true,  false);
    ADD_ATTR16(ICCOA_BLE_HDL_UNION_TX_CCCD,   0x000Fu, UUID16_CCCD,        true,  true);

#undef ADD_ATTR16
#undef ADD_ATTR128
    return n;
}

static size_t att_read_attr_value(iccoa_ble_hci_t *ctx, uint16_t handle,
                                  uint8_t *out, size_t cap) {
    iccoa_ble_wifi_creds_t wifi;
    uint16_t sc_cccd, un_cccd;
    bool pin_ok = false;
    ble_mutex_lock(&ctx->state_lock);
    wifi    = ctx->cfg.wifi;
    sc_cccd = ctx->gatt_sc_cccd;
    un_cccd = ctx->union_cccd;
    pin_ok  = ctx->union_pin_verified;
    ble_mutex_unlock(&ctx->state_lock);

    switch (handle) {
        case ICCOA_BLE_HDL_GAP_SVC:
            if (cap < 2u) return 0u;
            iccoa_wr_le16(out, UUID16_GAP_SVC);
            return 2u;

        case ICCOA_BLE_HDL_GAP_NAME_DECL:
            if (cap < 5u) return 0u;
            out[0] = 0x02u; /* Read */
            iccoa_wr_le16(out + 1u, ICCOA_BLE_HDL_GAP_NAME_VAL);
            iccoa_wr_le16(out + 3u, UUID16_DEV_NAME);
            return 5u;

        case ICCOA_BLE_HDL_GAP_NAME_VAL: {
            const char *nm = (wifi.car_name[0] != '\0') ? wifi.car_name : ICCOA_DEFAULT_SHORT_NAME;
            size_t n = ICCOA_MIN(strlen(nm), cap);
            memcpy(out, nm, n);
            return n;
        }

        case ICCOA_BLE_HDL_GAP_APPEAR_DECL:
            if (cap < 5u) return 0u;
            out[0] = 0x02u; /* Read */
            iccoa_wr_le16(out + 1u, ICCOA_BLE_HDL_GAP_APPEAR_VAL);
            iccoa_wr_le16(out + 3u, UUID16_APPEARANCE);
            return 5u;

        case ICCOA_BLE_HDL_GAP_APPEAR_VAL:
            if (cap < 2u) return 0u;
            iccoa_wr_le16(out, 0x0000u);
            return 2u;

        case ICCOA_BLE_HDL_GATT_SVC:
            if (cap < 2u) return 0u;
            iccoa_wr_le16(out, UUID16_GATT_SVC);
            return 2u;

        case ICCOA_BLE_HDL_GATT_SC_DECL:
            if (cap < 5u) return 0u;
            out[0] = 0x20u; /* Indicate */
            iccoa_wr_le16(out + 1u, ICCOA_BLE_HDL_GATT_SC_VAL);
            iccoa_wr_le16(out + 3u, UUID16_SVC_CHANGED);
            return 5u;

        case ICCOA_BLE_HDL_GATT_SC_VAL:
            if (cap < 4u) return 0u;
            iccoa_wr_le16(out + 0u, 0x0001u);
            iccoa_wr_le16(out + 2u, 0xFFFFu);
            return 4u;

        case ICCOA_BLE_HDL_GATT_SC_CCCD:
            if (cap < 2u) return 0u;
            iccoa_wr_le16(out, sc_cccd);
            return 2u;

        case ICCOA_BLE_HDL_UNION_SVC:
            if (cap < 16u) return 0u;
            memcpy(out, k_uuid_union_svc, 16u);
            return 16u;

        case ICCOA_BLE_HDL_UNION_RX_DECL:
            if (cap < 19u) return 0u;
            out[0] = 0x0Cu; /* Write Without Response (0x04) | Write (0x08) */
            iccoa_wr_le16(out + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
            memcpy(out + 3u, k_uuid_union_rx, 16u);
            return 19u;

        case ICCOA_BLE_HDL_UNION_TX_DECL:
            if (cap < 19u) return 0u;
            out[0] = 0x12u; /* Read (0x02) | Notify (0x10) */
            iccoa_wr_le16(out + 1u, ICCOA_BLE_HDL_UNION_TX_VAL);
            memcpy(out + 3u, k_uuid_union_tx, 16u);
            return 19u;

        case ICCOA_BLE_HDL_UNION_TX_VAL: {
            if (!pin_ok) {
                return 0u;
            }
            char jbuf[ICCOA_BLE_MAX_JSON_LEN];
            int jlen = iccoa_ble_build_server_info_json(&wifi, jbuf, sizeof(jbuf));
            if (jlen <= 0) return 0u;
            size_t n = ICCOA_MIN((size_t)jlen, cap);
            memcpy(out, jbuf, n);
            return n;
        }

        case ICCOA_BLE_HDL_UNION_TX_CCCD:
            if (cap < 2u) return 0u;
            iccoa_wr_le16(out, un_cccd);
            return 2u;

        default:
            return 0u;
    }
}

static bool att_uuid_matches(const att_attr_meta_t *attr, const uint8_t *req_uuid, size_t req_len) {
    if (req_len == attr->uuid_len) {
        return memcmp(attr->uuid, req_uuid, req_len) == 0;
    }
    /* Match 16-bit SIG attribute against Bluetooth Base 128-bit UUID */
    if (attr->uuid_len == 2u && req_len == 16u) {
        static const uint8_t k_bt_base_lo[12] = {
            0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00
        };
        if (memcmp(req_uuid, k_bt_base_lo, 12u) == 0 &&
            req_uuid[14] == 0x00u && req_uuid[15] == 0x00u &&
            req_uuid[12] == attr->uuid[0] && req_uuid[13] == attr->uuid[1]) {
            return true;
        }
    }
    return false;
}

/* Unconditionally emit ...9102 Handle Value Notification (0x1B) after ...9101 Write.
 * Works identically for Samsung (NO CCCD 0x2902 write) and Xiaomi/OPPO/vivo (writes 0x2902).
 * Auto-chunks across multiple notifications if eff_mtu < json_len + 3. */
static void ble_process_union_client_write(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                                           uint8_t rx_att_op,
                                           const uint8_t *payload, size_t payload_len) {
    iccoa_ble_client_info_t cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    int parse_rc = iccoa_ble_parse_client_info_json((const char *)payload, payload_len, &cinfo);

    iccoa_ble_hci_callbacks_t cbs;
    iccoa_ble_wifi_creds_t wifi_snap;
    uint16_t eff_mtu;
    char trusted_snap[ICCOA_BLE_MAX_TRUSTED_IDS][ICCOA_BLE_TRUSTED_ID_MAX_LEN];
    size_t trusted_cnt = 0u;
    ble_mutex_lock(&ctx->state_lock);
    cinfo.cccd_written = (ctx->union_cccd & 0x0001u) != 0u;
    ctx->stats.client_writes_rx++;
    cbs         = ctx->cbs;
    wifi_snap   = ctx->cfg.wifi;
    eff_mtu     = ctx->att_mtu ? ctx->att_mtu : ICCOA_BLE_ATT_DEFAULT_MTU;
    trusted_cnt = ICCOA_MIN(ctx->trusted_id_count, (size_t)ICCOA_BLE_MAX_TRUSTED_IDS);
    if (trusted_cnt > 0u) {
        memcpy(trusted_snap, ctx->trusted_ids, trusted_cnt * sizeof(trusted_snap[0]));
    }
    ble_mutex_unlock(&ctx->state_lock);

    const char *trusted_ptrs[ICCOA_BLE_MAX_TRUSTED_IDS];
    for (size_t i = 0u; i < trusted_cnt; i++) {
        trusted_ptrs[i] = trusted_snap[i];
    }

    const char *expected_pin = ble_effective_wifi_pin(&wifi_snap);
    bool trusted_reconnect = false;
    bool vivo_push_pin     = false;
    if (parse_rc != ICCOA_OK ||
        !iccoa_ble_verify_client_pin_ex(cinfo.pin_or_auth, expected_pin,
                                        cinfo.id, trusted_ptrs, trusted_cnt,
                                        &trusted_reconnect)) {
        if (parse_rc == ICCOA_OK && !ble_strict_pin_flag_set() &&
            iccoa_ble_is_vivo_push_pin_flow(&cinfo)) {
            vivo_push_pin = true;
            ICCOA_LOGI(TAG, "ICCOA BLE vivo ConTest push-PIN accepted (att_op=0x%02x id='%s' model='%s' name='%s' rx_len=%u) -> proceeding to ...9102",
                       (unsigned)rx_att_op, cinfo.id, cinfo.model, cinfo.name,
                       (unsigned)strlen(cinfo.pin_or_auth));
        } else {
            bool id_in_trusted = false;
            if (cinfo.id[0] != '\0') {
                for (size_t ti = 0u; ti < trusted_cnt; ti++) {
                    if (trusted_ptrs[ti] && strcmp(cinfo.id, trusted_ptrs[ti]) == 0) {
                        id_in_trusted = true;
                        break;
                    }
                }
            }
            ble_mutex_lock(&ctx->state_lock);
            ctx->union_pin_verified = false;
            ctx->stats.pin_rejects++;
            ble_mutex_unlock(&ctx->state_lock);
            ICCOA_LOGW(TAG, "ICCOA BLE PIN mismatch (att_op=0x%02x id='%s' model='%s' name='%s' rx_len=%u parse_rc=%d id_trusted=%d) -> rejecting ...9102 PSK disclosure",
                       (unsigned)rx_att_op, cinfo.id, cinfo.model, cinfo.name,
                       (unsigned)strlen(cinfo.pin_or_auth), parse_rc, id_in_trusted ? 1 : 0);
            return;
        }
    }

    if (trusted_reconnect) {
        ICCOA_LOGI(TAG, "ICCOA BLE trusted peer auto-reconnect accepted (att_op=0x%02x id='%s' model='%s' name='%s' rx_len=0)",
                   (unsigned)rx_att_op, cinfo.id, cinfo.model, cinfo.name);
    }
    (void)vivo_push_pin;

    ble_mutex_lock(&ctx->state_lock);
    ctx->union_pin_verified = true;
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "UnionShare ...9101 Write (%u B, att_op=0x%02x, cccd_written=%d): id=%s model=%s name=%s band=%d type=%d",
               (unsigned)payload_len, (unsigned)rx_att_op, cinfo.cccd_written ? 1 : 0,
               cinfo.id, cinfo.model, cinfo.name, (int)cinfo.band, (int)cinfo.type);

    /* Notify upper layer BEFORE building reply so it can prep TCP 57209 or hot-update creds */
    if (cbs.on_client_info) {
        cbs.on_client_info(cbs.user, &cinfo, (const char *)payload, payload_len);
    }

    iccoa_ble_wifi_creds_t wifi;
    ble_mutex_lock(&ctx->state_lock);
    wifi    = ctx->cfg.wifi;
    eff_mtu = ctx->att_mtu ? ctx->att_mtu : ICCOA_BLE_ATT_DEFAULT_MTU;
    ble_mutex_unlock(&ctx->state_lock);

    char server_json[ICCOA_BLE_MAX_JSON_LEN];
    int jlen = iccoa_ble_build_server_info_json(&wifi, server_json, sizeof(server_json));
    if (jlen <= 0) {
        ICCOA_LOGE(TAG, "Failed to build UnionShare ...9102 Server Info JSON (rc=%d)", jlen);
        return;
    }

    size_t max_val = (eff_mtu > 3u) ? (size_t)(eff_mtu - 3u) : 20u;
    if (max_val > ICCOA_BLE_ATT_MAX_MTU - 3u) {
        max_val = ICCOA_BLE_ATT_MAX_MTU - 3u;
    }

    uint8_t ntf[3u + ICCOA_BLE_ATT_MAX_MTU];
    ntf[0] = ICCOA_ATT_OP_HANDLE_VAL_NTF;
    iccoa_wr_le16(ntf + 1u, ICCOA_BLE_HDL_UNION_TX_VAL);

    size_t off = 0u;
    uint32_t total_frags     = 0u;
    uint32_t total_ncp_waits = 0u;
    int last_rc = ICCOA_OK;
    while (off < (size_t)jlen) {
        size_t chunk = ICCOA_MIN((size_t)jlen - off, max_val);
        memcpy(ntf + 3u, server_json + off, chunk);
        uint32_t chunk_frags = 0u;
        uint32_t chunk_waits = 0u;
        int rc = ble_send_l2cap_pdu_ex(ctx, conn_handle, ICCOA_L2CAP_CID_ATT,
                                       ntf, 3u + chunk, &chunk_frags, &chunk_waits);
        total_frags     += chunk_frags;
        total_ncp_waits += chunk_waits;
        if (rc != ICCOA_OK) {
            last_rc = rc;
            break;
        }
        off += chunk;
    }

    if (last_rc != ICCOA_OK) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->union_ntf_pending_ack = false;
        ctx->union_ntf_frags       = 0u;
        ctx->stats.server_notifies_fail++;
        ble_mutex_unlock(&ctx->state_lock);
        ICCOA_LOGE(TAG, "UnionShare ...9102 Notify FAILED at off=%u/%d (frags=%u att_op=0x%02x rc=%d:%s)",
                   (unsigned)off, jlen, (unsigned)total_frags,
                   (unsigned)rx_att_op, last_rc, iccoa_err_str(last_rc));
        return;
    }

    uint16_t log_le_mtu    = 27u;
    uint16_t log_le_win    = ICCOA_BLE_LE_ACL_TX_WINDOW;
    bool     already_acked = false;
    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.server_notifies_tx++;
    log_le_mtu = ctx->controller_acl_mtu ? ctx->controller_acl_mtu : 27u;
    log_le_win = ble_effective_le_acl_window(ctx->le_acl_max_pkts);
    if (ctx->connected && ctx->conn_handle == conn_handle && total_frags > 0u) {
        if (ctx->le_acl_inflight == 0u) {
            already_acked              = true;
            ctx->union_ntf_pending_ack = false;
            ctx->union_ntf_frags       = 0u;
            ctx->stats.union_notifies_acked++;
        } else {
            ctx->union_ntf_pending_ack = true;
            ctx->union_ntf_frags       = total_frags;
        }
    } else {
        ctx->union_ntf_pending_ack = false;
        ctx->union_ntf_frags       = 0u;
    }
    ble_mutex_unlock(&ctx->state_lock);
    uint16_t log_freq = wifi.freq_mhz ? wifi.freq_mhz : iccoa_ble_wifi_channel_to_freq(wifi.channel);
    if (log_freq == 0u) log_freq = 5745u;
    uint16_t log_port = wifi.port ? wifi.port : ICCOA_PORT_AUTH;
    int32_t  log_type = wifi.wifi_type ? wifi.wifi_type : ICCOA_BLE_WIFI_TYPE_SOFTAP;
    /* Privacy guard: NEVER log plaintext psk or raw server_json! */
    ICCOA_LOGI(TAG, "UnionShare ...9102 Notify sent (json_len=%d, frags=%u, mtu=%u, att_op=0x%02x, hdl=0x%04x le_mtu=%u le_win=%u ncp_waits=%u, ssid=\"%s\", freq=%u, port=\"%u\", type=%d, psk_len=%u)",
               jlen, (unsigned)total_frags, (unsigned)eff_mtu, (unsigned)rx_att_op,
               (unsigned)conn_handle, (unsigned)log_le_mtu, (unsigned)log_le_win, (unsigned)total_ncp_waits,
               wifi.ssid, (unsigned)log_freq, (unsigned)log_port, (int)log_type,
               (unsigned)strlen(wifi.psk));
    if (already_acked) {
        ICCOA_LOGI(TAG, "UnionShare ...9102 Notify ACKed by controller (frags=%u completed, inflight=0)",
                   (unsigned)total_frags);
    }
    if (cbs.on_notify_sent) {
        cbs.on_notify_sent(cbs.user, &cinfo, server_json, (size_t)jlen);
    }
}

static void att_handle_pdu(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                           const uint8_t *pdu, size_t len) {
    if (len < 1u) {
        return;
    }
    uint8_t op = pdu[0];

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.att_reqs_rx++;
    uint16_t eff_mtu = ctx->att_mtu ? ctx->att_mtu : ICCOA_BLE_ATT_DEFAULT_MTU;
    ble_mutex_unlock(&ctx->state_lock);

    att_attr_meta_t table[15];
    size_t table_len = att_get_attr_table(table);

    switch (op) {
        case ICCOA_ATT_OP_EXCHANGE_MTU_REQ: {
            if (len < 3u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t cli_mtu = iccoa_rd_le16(pdu + 1u);
            if (cli_mtu < ICCOA_BLE_ATT_DEFAULT_MTU) cli_mtu = ICCOA_BLE_ATT_DEFAULT_MTU;
            uint16_t srv_mtu = ICCOA_BLE_ATT_MAX_MTU;
            uint16_t neg_mtu = ICCOA_MIN(cli_mtu, srv_mtu);
            if (neg_mtu < ICCOA_BLE_ATT_DEFAULT_MTU) neg_mtu = ICCOA_BLE_ATT_DEFAULT_MTU;

            ble_mutex_lock(&ctx->state_lock);
            ctx->att_mtu       = neg_mtu;
            ctx->stats.att_mtu = neg_mtu;
            ble_mutex_unlock(&ctx->state_lock);

            uint8_t rsp[3];
            rsp[0] = ICCOA_ATT_OP_EXCHANGE_MTU_RSP;
            iccoa_wr_le16(rsp + 1u, srv_mtu);
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, sizeof(rsp));
            ICCOA_LOGI(TAG, "ATT Exchange MTU: hdl=0x%04x client=%u server=%u -> eff=%u",
                       (unsigned)conn_handle, (unsigned)cli_mtu, (unsigned)srv_mtu, (unsigned)neg_mtu);
            return;
        }

        case ICCOA_ATT_OP_FIND_INFO_REQ: {
            if (len < 5u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t start_h = iccoa_rd_le16(pdu + 1u);
            uint16_t end_h   = iccoa_rd_le16(pdu + 3u);
            if (start_h == 0u || start_h > end_h) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_INVALID_HANDLE);
                return;
            }
            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            size_t pos = 2u;
            uint8_t fmt = 0u;
            for (size_t i = 0; i < table_len; i++) {
                if (table[i].handle < start_h || table[i].handle > end_h) continue;
                uint8_t cur_fmt = (table[i].uuid_len == 2u) ? 0x01u : 0x02u;
                size_t item_len = 2u + table[i].uuid_len;
                if (fmt == 0u) {
                    fmt = cur_fmt;
                } else if (fmt != cur_fmt) {
                    break;
                }
                if (pos + item_len > eff_mtu) break;
                iccoa_wr_le16(rsp + pos, table[i].handle);
                memcpy(rsp + pos + 2u, table[i].uuid, table[i].uuid_len);
                pos += item_len;
            }
            if (fmt == 0u) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_ATTR_NOT_FOUND);
                return;
            }
            rsp[0] = ICCOA_ATT_OP_FIND_INFO_RSP;
            rsp[1] = fmt;
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, pos);
            return;
        }

        case ICCOA_ATT_OP_FIND_BY_TYPE_REQ: {
            if (len < 7u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t start_h = iccoa_rd_le16(pdu + 1u);
            uint16_t end_h   = iccoa_rd_le16(pdu + 3u);
            uint16_t type16  = iccoa_rd_le16(pdu + 5u);
            const uint8_t *want_val = pdu + 7u;
            size_t want_len = len - 7u;
            if (start_h == 0u || start_h > end_h) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_INVALID_HANDLE);
                return;
            }
            uint8_t type_le[2];
            iccoa_wr_le16(type_le, type16);
            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            size_t pos = 1u;
            uint8_t vbuf[256];
            for (size_t i = 0; i < table_len; i++) {
                if (table[i].handle < start_h || table[i].handle > end_h) continue;
                if (!att_uuid_matches(&table[i], type_le, 2u)) continue;
                size_t vlen = att_read_attr_value(ctx, table[i].handle, vbuf, sizeof(vbuf));
                if (vlen == want_len && (want_len == 0u || memcmp(vbuf, want_val, want_len) == 0)) {
                    if (pos + 4u > eff_mtu) break;
                    iccoa_wr_le16(rsp + pos, table[i].handle);
                    iccoa_wr_le16(rsp + pos + 2u, table[i].group_end);
                    pos += 4u;
                }
            }
            if (pos == 1u) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_ATTR_NOT_FOUND);
                return;
            }
            rsp[0] = ICCOA_ATT_OP_FIND_BY_TYPE_RSP;
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, pos);
            return;
        }

        case ICCOA_ATT_OP_READ_BY_TYPE_REQ: {
            if (len != 7u && len != 21u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t start_h = iccoa_rd_le16(pdu + 1u);
            uint16_t end_h   = iccoa_rd_le16(pdu + 3u);
            const uint8_t *req_uuid = pdu + 5u;
            size_t req_ulen = len - 5u;
            if (start_h == 0u || start_h > end_h) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_INVALID_HANDLE);
                return;
            }
            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            uint8_t vbuf[ICCOA_BLE_ATT_MAX_MTU];
            size_t pos = 2u;
            size_t entry_len = 0u;
            for (size_t i = 0; i < table_len; i++) {
                if (table[i].handle < start_h || table[i].handle > end_h) continue;
                if (!att_uuid_matches(&table[i], req_uuid, req_ulen)) continue;
                if (!table[i].readable) {
                    if (entry_len == 0u) {
                        (void)att_send_error(ctx, conn_handle, op, table[i].handle, ATT_ERR_READ_NOT_PERM);
                        return;
                    }
                    break;
                }
                size_t vlen = att_read_attr_value(ctx, table[i].handle, vbuf, sizeof(vbuf));
                size_t max_val_in_item = (eff_mtu > 4u) ? (size_t)(eff_mtu - 4u) : 1u;
                if (max_val_in_item > 253u) max_val_in_item = 253u;
                if (vlen > max_val_in_item) vlen = max_val_in_item;
                size_t cur_len = 2u + vlen;
                if (entry_len == 0u) {
                    entry_len = cur_len;
                } else if (cur_len != entry_len) {
                    break; /* BT Core Spec: all items in one Read By Type Rsp must have equal length */
                }
                if (pos + cur_len > eff_mtu) break;
                iccoa_wr_le16(rsp + pos, table[i].handle);
                memcpy(rsp + pos + 2u, vbuf, vlen);
                pos += cur_len;
            }
            if (entry_len == 0u) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_ATTR_NOT_FOUND);
                return;
            }
            rsp[0] = ICCOA_ATT_OP_READ_BY_TYPE_RSP;
            rsp[1] = (uint8_t)entry_len;
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, pos);
            return;
        }

        case ICCOA_ATT_OP_READ_BY_GRP_REQ: {
            if (len != 7u && len != 21u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t start_h = iccoa_rd_le16(pdu + 1u);
            uint16_t end_h   = iccoa_rd_le16(pdu + 3u);
            const uint8_t *req_uuid = pdu + 5u;
            size_t req_ulen = len - 5u;
            if (start_h == 0u || start_h > end_h) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_INVALID_HANDLE);
                return;
            }
            /* Only Primary Service (0x2800) grouping is exposed */
            uint8_t prim_le[2];
            iccoa_wr_le16(prim_le, UUID16_PRIMARY_SVC);
            att_attr_meta_t prim_meta;
            memset(&prim_meta, 0, sizeof(prim_meta));
            prim_meta.uuid_len = 2u;
            memcpy(prim_meta.uuid, prim_le, 2u);
            if (!att_uuid_matches(&prim_meta, req_uuid, req_ulen)) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_ATTR_NOT_FOUND);
                return;
            }

            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            uint8_t vbuf[32];
            size_t pos = 2u;
            size_t entry_len = 0u;
            for (size_t i = 0; i < table_len; i++) {
                if (table[i].handle < start_h || table[i].handle > end_h) continue;
                if (table[i].uuid_len != 2u || iccoa_rd_le16(table[i].uuid) != UUID16_PRIMARY_SVC) {
                    continue;
                }
                size_t vlen = att_read_attr_value(ctx, table[i].handle, vbuf, sizeof(vbuf));
                size_t cur_len = 4u + vlen;
                if (entry_len == 0u) {
                    entry_len = cur_len;
                } else if (cur_len != entry_len) {
                    break; /* Separate 16-bit services (6B) from 128-bit UnionShare (20B) */
                }
                if (pos + cur_len > eff_mtu) break;
                iccoa_wr_le16(rsp + pos + 0u, table[i].handle);
                iccoa_wr_le16(rsp + pos + 2u, table[i].group_end);
                memcpy(rsp + pos + 4u, vbuf, vlen);
                pos += cur_len;
            }
            if (entry_len == 0u) {
                (void)att_send_error(ctx, conn_handle, op, start_h, ATT_ERR_ATTR_NOT_FOUND);
                return;
            }
            rsp[0] = ICCOA_ATT_OP_READ_BY_GRP_RSP;
            rsp[1] = (uint8_t)entry_len;
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, pos);
            return;
        }

        case ICCOA_ATT_OP_READ_REQ:
        case ICCOA_ATT_OP_READ_BLOB_REQ: {
            bool is_blob = (op == ICCOA_ATT_OP_READ_BLOB_REQ);
            if ((is_blob && len < 5u) || (!is_blob && len < 3u)) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t hdl = iccoa_rd_le16(pdu + 1u);
            uint16_t off = is_blob ? iccoa_rd_le16(pdu + 3u) : 0u;
            const att_attr_meta_t *found = NULL;
            for (size_t i = 0; i < table_len; i++) {
                if (table[i].handle == hdl) {
                    found = &table[i];
                    break;
                }
            }
            if (!found) {
                (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_INVALID_HANDLE);
                return;
            }
            if (!found->readable) {
                (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_READ_NOT_PERM);
                return;
            }
            uint8_t vbuf[ICCOA_BLE_MAX_JSON_LEN];
            size_t vlen = att_read_attr_value(ctx, hdl, vbuf, sizeof(vbuf));
            if (off > vlen) {
                (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_INVALID_OFFSET);
                return;
            }
            size_t chunk = ICCOA_MIN(vlen - off, (size_t)(eff_mtu - 1u));
            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            rsp[0] = is_blob ? ICCOA_ATT_OP_READ_BLOB_RSP : ICCOA_ATT_OP_READ_RSP;
            if (chunk > 0u) {
                memcpy(rsp + 1u, vbuf + off, chunk);
            }
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, 1u + chunk);
            return;
        }

        case ICCOA_ATT_OP_WRITE_REQ:
        case ICCOA_ATT_OP_WRITE_CMD: {
            bool is_req = (op == ICCOA_ATT_OP_WRITE_REQ);
            if (len < 3u) {
                if (is_req) (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t hdl = iccoa_rd_le16(pdu + 1u);
            const uint8_t *val = pdu + 3u;
            size_t vlen = len - 3u;

            if (hdl == ICCOA_BLE_HDL_GATT_SC_CCCD || hdl == ICCOA_BLE_HDL_UNION_TX_CCCD) {
                if (vlen != 2u) {
                    if (is_req) (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_INVALID_ATTR_LEN);
                    return;
                }
                uint16_t cccd_val = iccoa_rd_le16(val);
                ble_mutex_lock(&ctx->state_lock);
                if (hdl == ICCOA_BLE_HDL_GATT_SC_CCCD) {
                    ctx->gatt_sc_cccd = cccd_val;
                } else {
                    ctx->union_cccd       = cccd_val;
                    ctx->stats.union_cccd = cccd_val;
                }
                ble_mutex_unlock(&ctx->state_lock);
                if (is_req) {
                    uint8_t wrsp = ICCOA_ATT_OP_WRITE_RSP;
                    (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, &wrsp, 1u);
                }
                ICCOA_LOGD(TAG, "ATT CCCD Write hdl=0x%04x val=0x%04x", (unsigned)hdl, (unsigned)cccd_val);
                return;
            }

            if (hdl == ICCOA_BLE_HDL_UNION_RX_VAL) {
                /* Reply Write Response FIRST so client's ATT transaction closes cleanly */
                if (is_req) {
                    uint8_t wrsp = ICCOA_ATT_OP_WRITE_RSP;
                    int wrc = ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, &wrsp, 1u);
                    if (wrc != ICCOA_OK) {
                        ICCOA_LOGW(TAG, "ATT Write Rsp for ...9101 failed (hdl=0x%04x rc=%d:%s) -> aborting Notify",
                                   (unsigned)conn_handle, wrc, iccoa_err_str(wrc));
                        return;
                    }
                }
                ble_process_union_client_write(ctx, conn_handle, op, val, vlen);
                return;
            }

            if (is_req) {
                bool exists = false;
                for (size_t i = 0; i < table_len; i++) {
                    if (table[i].handle == hdl) { exists = true; break; }
                }
                (void)att_send_error(ctx, conn_handle, op, hdl,
                                     exists ? ATT_ERR_WRITE_NOT_PERM : ATT_ERR_INVALID_HANDLE);
            }
            return;
        }

        case ICCOA_ATT_OP_PREP_WRITE_REQ: {
            if (len < 5u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint16_t hdl = iccoa_rd_le16(pdu + 1u);
            uint16_t off = iccoa_rd_le16(pdu + 3u);
            const uint8_t *val = pdu + 5u;
            size_t vlen = len - 5u;
            if (hdl != ICCOA_BLE_HDL_UNION_RX_VAL) {
                (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_WRITE_NOT_PERM);
                return;
            }
            if ((size_t)off + vlen > sizeof(ctx->prep_buf)) {
                (void)att_send_error(ctx, conn_handle, op, hdl, ATT_ERR_INVALID_OFFSET);
                return;
            }
            if (!ctx->prep_active || ctx->prep_handle != hdl) {
                ctx->prep_active = true;
                ctx->prep_handle = hdl;
                ctx->prep_len    = 0u;
            }
            if (vlen > 0u) {
                memcpy(ctx->prep_buf + off, val, vlen);
            }
            if ((uint16_t)(off + vlen) > ctx->prep_len) {
                ctx->prep_len = (uint16_t)(off + vlen);
            }
            uint8_t rsp[ICCOA_BLE_ATT_MAX_MTU];
            size_t rlen = ICCOA_MIN(len, (size_t)eff_mtu);
            rsp[0] = ICCOA_ATT_OP_PREP_WRITE_RSP;
            memcpy(rsp + 1u, pdu + 1u, rlen - 1u);
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, rsp, rlen);
            return;
        }

        case ICCOA_ATT_OP_EXEC_WRITE_REQ: {
            if (len < 2u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_INVALID_PDU);
                return;
            }
            uint8_t flags = pdu[1];
            uint8_t rsp = ICCOA_ATT_OP_EXEC_WRITE_RSP;
            int erc = ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_ATT, &rsp, 1u);

            if (erc == ICCOA_OK && flags == 0x01u && ctx->prep_active &&
                ctx->prep_handle == ICCOA_BLE_HDL_UNION_RX_VAL) {
                uint8_t copy[ICCOA_BLE_MAX_JSON_LEN];
                size_t clen = ctx->prep_len;
                memcpy(copy, ctx->prep_buf, clen);
                ctx->prep_active = false;
                ctx->prep_len    = 0u;
                ble_process_union_client_write(ctx, conn_handle, op, copy, clen);
            } else {
                if (erc != ICCOA_OK) {
                    ICCOA_LOGW(TAG, "ATT Execute Write Rsp failed (hdl=0x%04x rc=%d:%s)",
                               (unsigned)conn_handle, erc, iccoa_err_str(erc));
                }
                ctx->prep_active = false;
                ctx->prep_len    = 0u;
            }
            return;
        }

        default:
            /* Commands (bit 6 set, e.g. Signed Write) never receive ATT Error Response */
            if ((op & 0x40u) == 0u) {
                (void)att_send_error(ctx, conn_handle, op, 0x0000u, ATT_ERR_REQ_NOT_SUPPORTED);
            }
            return;
    }
}

static void ble_handle_l2cap_pdu(iccoa_ble_hci_t *ctx, uint16_t conn_handle,
                                 uint16_t cid, const uint8_t *pdu, size_t len) {
    if (cid == ICCOA_L2CAP_CID_ATT) {
        att_handle_pdu(ctx, conn_handle, pdu, len);
    } else if (cid == ICCOA_L2CAP_CID_LE_SIG && len >= 4u) {
        /* Reject unsupported LE signaling commands cleanly so Android never stalls */
        uint8_t sig_code = pdu[0];
        uint8_t sig_id   = pdu[1];
        if (sig_code != 0x01u) {
            uint8_t rej[6] = { 0x01u, sig_id, 0x02u, 0x00u, 0x00u, 0x00u };
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_LE_SIG, rej, sizeof(rej));
        }
    } else if (cid == ICCOA_L2CAP_CID_SMP && len >= 1u) {
        /* UnionShare requires no BLE pairing/bonding -> reject SMP Pairing Req immediately */
        if (pdu[0] == 0x01u) {
            uint8_t fail[2] = { 0x05u, 0x05u }; /* Pairing Failed: Pairing Not Supported */
            (void)ble_send_l2cap_pdu(ctx, conn_handle, ICCOA_L2CAP_CID_SMP, fail, sizeof(fail));
        }
    }
}

static void ble_handle_acl_packet(iccoa_ble_hci_t *ctx, const uint8_t *acl, size_t len) {
    if (len < 4u) {
        return;
    }
    uint16_t hflags  = iccoa_rd_le16(acl + 0u);
    uint16_t handle  = (uint16_t)(hflags & 0x0FFFu);
    uint8_t  pb_flag = (uint8_t)((hflags >> 12) & 0x03u);
    uint16_t dlen    = iccoa_rd_le16(acl + 2u);
    if ((size_t)dlen + 4u > len) {
        return;
    }
    const uint8_t *payload = acl + 4u;

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.acl_pkts_rx++;
    bool conn_ok = (ctx->connected && ctx->conn_handle == handle);
    ble_mutex_unlock(&ctx->state_lock);
    if (!conn_ok) {
        return;
    }

    if (pb_flag == 0x02u || pb_flag == 0x00u) {
        /* Start of new L2CAP SDU */
        if (dlen < 4u) {
            ctx->l2cap_rx_active = false;
            return;
        }
        uint16_t l2_len = iccoa_rd_le16(payload + 0u);
        uint16_t l2_cid = iccoa_rd_le16(payload + 2u);
        if (l2_len > sizeof(ctx->l2cap_rx_buf)) {
            ICCOA_LOGW(TAG, "Dropping oversized L2CAP PDU (%u B, cid=0x%04x)",
                       (unsigned)l2_len, (unsigned)l2_cid);
            ctx->l2cap_rx_active = false;
            return;
        }
        size_t body = (size_t)dlen - 4u;
        if (body > l2_len) {
            body = l2_len;
        }
        if (body > 0u) {
            memcpy(ctx->l2cap_rx_buf, payload + 4u, body);
        }
        ctx->l2cap_rx_cid      = l2_cid;
        ctx->l2cap_rx_expected = l2_len;
        ctx->l2cap_rx_got      = (uint16_t)body;
        ctx->l2cap_rx_active   = true;
    } else if (pb_flag == 0x01u) {
        /* Continuing ACL fragment */
        if (!ctx->l2cap_rx_active) {
            return;
        }
        size_t remain = (size_t)ctx->l2cap_rx_expected - (size_t)ctx->l2cap_rx_got;
        size_t take   = ICCOA_MIN((size_t)dlen, remain);
        if (take > 0u) {
            memcpy(ctx->l2cap_rx_buf + ctx->l2cap_rx_got, payload, take);
            ctx->l2cap_rx_got = (uint16_t)(ctx->l2cap_rx_got + take);
        }
    } else {
        return;
    }

    if (ctx->l2cap_rx_active && ctx->l2cap_rx_got >= ctx->l2cap_rx_expected) {
        uint16_t cid = ctx->l2cap_rx_cid;
        uint16_t plen = ctx->l2cap_rx_expected;
        ctx->l2cap_rx_active = false;
        ctx->l2cap_rx_got    = 0u;
        ble_handle_l2cap_pdu(ctx, handle, cid, ctx->l2cap_rx_buf, plen);
    }
}

/* ============================================================================
 * 10. Asynchronous HCI Event Dispatch (LE Connect / Disconnect + Auto-Resume Adv)
 * ============================================================================ */

static void ble_handle_hci_event(iccoa_ble_hci_t *ctx, const uint8_t *evt, size_t len) {
    if (len < 2u) {
        return;
    }
    uint8_t evt_code = evt[0];

    if (evt_code == ICCOA_HCI_EVT_LE_META && len >= 3u) {
        uint8_t plen   = evt[1];
        uint8_t subevt = evt[2];
        if ((subevt == ICCOA_HCI_LE_SUBEVT_CONN_COMP && len >= 14u) ||
            (subevt == ICCOA_HCI_LE_SUBEVT_ENH_CONN_COMP && len >= 14u)) {
            uint8_t status = evt[3];
            uint16_t handle = (uint16_t)(iccoa_rd_le16(evt + 4u) & 0x0FFFu);
            uint8_t peer_type = evt[7];
            uint8_t peer_addr[6];
            memcpy(peer_addr, evt + 8u, 6u);
            if (status != 0x00u) {
                ICCOA_LOGW(TAG, "LE Connection Complete failed: status=0x%02x", (unsigned)status);
                return;
            }

            iccoa_ble_hci_callbacks_t cbs;
            ble_mutex_lock(&ctx->state_lock);
            ctx->connected             = true;
            ctx->conn_handle           = handle;
            ctx->att_mtu               = ICCOA_BLE_ATT_DEFAULT_MTU;
            ctx->le_acl_inflight       = 0u;
            ctx->union_ntf_pending_ack = false;
            ctx->union_ntf_frags       = 0u;
            ctx->gatt_sc_cccd          = 0u;
            ctx->union_cccd            = 0u;
            ctx->union_pin_verified    = false;
            ctx->l2cap_rx_active       = false;
            ctx->l2cap_rx_got          = 0u;
            ctx->prep_active           = false;
            ctx->prep_len              = 0u;
            ctx->stats.connected       = true;
            ctx->stats.adv_enabled     = false; /* Controller auto-stops ADV on LE connection */
            ctx->stats.conn_handle     = handle;
            ctx->stats.att_mtu         = ICCOA_BLE_ATT_DEFAULT_MTU;
            ctx->stats.le_acl_inflight = 0u;
            ctx->stats.union_cccd      = 0u;
            ctx->stats.ble_connects++;
            cbs = ctx->cbs;
            ble_mutex_unlock(&ctx->state_lock);

            ICCOA_LOGI(TAG, "BLE peer connected: handle=0x%04x addr=%02x:%02x:%02x:%02x:%02x:%02x (type=%u)",
                       (unsigned)handle,
                       peer_addr[5], peer_addr[4], peer_addr[3],
                       peer_addr[2], peer_addr[1], peer_addr[0],
                       (unsigned)peer_type);
            if (cbs.on_ble_connected) {
                cbs.on_ble_connected(cbs.user, handle, peer_type, peer_addr);
            }
        } else if (subevt == ICCOA_HCI_LE_SUBEVT_DATA_LEN_CHG) {
            /* BT Core Spec Vol 4 Part E §7.7.65.7: plen == 11 (len >= 13) */
            if (plen >= 11u && len >= 13u) {
                uint16_t handle    = (uint16_t)(iccoa_rd_le16(evt + 3u) & 0x0FFFu);
                uint16_t tx_octets = iccoa_rd_le16(evt + 5u);
                uint16_t tx_time   = iccoa_rd_le16(evt + 7u);
                uint16_t rx_octets = iccoa_rd_le16(evt + 9u);
                uint16_t rx_time   = iccoa_rd_le16(evt + 11u);
                ble_mutex_lock(&ctx->state_lock);
                ctx->stats.dle_events_rx++;
                ble_mutex_unlock(&ctx->state_lock);
                ICCOA_LOGI(TAG, "BLE DLE changed: handle=0x%04x tx=%uB/%uus rx=%uB/%uus",
                           (unsigned)handle, (unsigned)tx_octets, (unsigned)tx_time,
                           (unsigned)rx_octets, (unsigned)rx_time);
            } else {
                ICCOA_LOGW(TAG, "Truncated LE_Data_Length_Change (0x3E/0x07): plen=%u len=%u",
                           (unsigned)plen, (unsigned)len);
            }
        } else if (subevt == ICCOA_HCI_LE_SUBEVT_CONN_UPDATE) {
            /* BT Core Spec Vol 4 Part E §7.7.65.3: plen == 10 (len >= 12) */
            if (plen >= 10u && len >= 12u) {
                uint8_t  status   = evt[3];
                uint16_t handle   = (uint16_t)(iccoa_rd_le16(evt + 4u) & 0x0FFFu);
                uint16_t interval = iccoa_rd_le16(evt + 6u);
                uint16_t latency  = iccoa_rd_le16(evt + 8u);
                uint16_t timeout  = iccoa_rd_le16(evt + 10u);
                ble_mutex_lock(&ctx->state_lock);
                ctx->stats.conn_update_events_rx++;
                ble_mutex_unlock(&ctx->state_lock);
                ICCOA_LOGI(TAG, "BLE conn update: status=0x%02x handle=0x%04x interval=%u latency=%u timeout=%u",
                           (unsigned)status, (unsigned)handle,
                           (unsigned)interval, (unsigned)latency, (unsigned)timeout);
            } else {
                ICCOA_LOGW(TAG, "Truncated LE_Connection_Update_Complete (0x3E/0x03): plen=%u len=%u",
                           (unsigned)plen, (unsigned)len);
            }
        }
    } else if (evt_code == ICCOA_HCI_EVT_DISCONN_COMPLETE && len >= 6u) {
        uint8_t status  = evt[2];
        uint16_t handle = (uint16_t)(iccoa_rd_le16(evt + 3u) & 0x0FFFu);
        uint8_t reason  = evt[5];
        if (status != 0x00u) {
            return;
        }

        iccoa_ble_hci_callbacks_t cbs;
        bool was_connected = false;
        ble_mutex_lock(&ctx->state_lock);
        if (ctx->connected && ctx->conn_handle == handle) {
            was_connected              = true;
            ctx->connected             = false;
            ctx->conn_handle           = 0xFFFFu;
            ctx->att_mtu               = ICCOA_BLE_ATT_DEFAULT_MTU;
            ctx->le_acl_inflight       = 0u;
            ctx->union_ntf_pending_ack = false;
            ctx->union_ntf_frags       = 0u;
            ctx->gatt_sc_cccd          = 0u;
            ctx->union_cccd            = 0u;
            ctx->union_pin_verified    = false;
            ctx->l2cap_rx_active       = false;
            ctx->l2cap_rx_cid          = 0u;
            ctx->l2cap_rx_expected     = 0u;
            ctx->l2cap_rx_got          = 0u;
            ctx->prep_active           = false;
            ctx->prep_handle           = 0u;
            ctx->prep_len              = 0u;
            ctx->stats.connected       = false;
            ctx->stats.conn_handle     = 0xFFFFu;
            ctx->stats.att_mtu         = ICCOA_BLE_ATT_DEFAULT_MTU;
            ctx->stats.le_acl_inflight = 0u;
            ctx->stats.union_cccd      = 0u;
            ctx->stats.ble_disconnects++;
        }
        cbs = ctx->cbs;
        ble_mutex_unlock(&ctx->state_lock);

        ICCOA_LOGI(TAG, "BLE peer disconnected: handle=0x%04x reason=0x%02x (was_connected=%d)",
                   (unsigned)handle, (unsigned)reason, was_connected ? 1 : 0);

        if (cbs.on_ble_disconnected) {
            cbs.on_ble_disconnected(cbs.user, handle, reason);
        }

        if (was_connected) {
            ble_mutex_lock(&ctx->adv_lock);
            ble_mutex_lock(&ctx->state_lock);
            bool should_resume = (ctx->stats.initialized && !ctx->stats.adv_paused &&
                                  !ctx->connected && !ctx->shutting_down);
            bool need_refresh  = ctx->adv_dirty;
            ble_mutex_unlock(&ctx->state_lock);

            if (should_resume) {
                if (need_refresh) {
                    (void)ble_hci_program_adv_payloads(ctx);
                }
                /* Re-check under adv_lock->state_lock right before Adv_Enable(1) */
                ble_mutex_lock(&ctx->state_lock);
                bool still_ok = (ctx->stats.initialized && !ctx->stats.adv_paused &&
                                 !ctx->connected && !ctx->shutting_down &&
                                 !ctx->stats.adv_enabled);
                ble_mutex_unlock(&ctx->state_lock);
                if (still_ok) {
                    int arc = ble_hci_set_adv_enable_hw(ctx, true);
                    if (arc != ICCOA_OK) {
                        ICCOA_LOGW(TAG, "Failed to auto-resume BLE advertising after disconnect (rc=%d)", arc);
                    }
                }
            }
            ble_mutex_unlock(&ctx->adv_lock);
        }
    } else if (evt_code == ICCOA_HCI_EVT_NUM_COMP_PKTS) {
        ble_handle_num_comp_pkts(ctx, evt, len);
    } else if (evt_code == ICCOA_HCI_EVT_DATA_BUF_OVERFLOW) {
        ble_handle_data_buf_overflow(ctx, evt, len);
    } else if (evt_code == ICCOA_HCI_EVT_HARDWARE_ERROR && len >= 3u) {
        ICCOA_LOGE(TAG, "HCI Hardware Error event: code=0x%02x", (unsigned)evt[2]);
    }
}

/* ============================================================================
 * 10b. Shared BT Hub Proxy Mode State Machine (v2.0.1 Single-Dongle Client)
 * ============================================================================ */

static bool ble_hub_probe_ctx(iccoa_ble_hci_t *ctx,
                              iccoa_ble_hub_info_t *out,
                              bool *out_transient_empty) {
    char path[256];
    uint32_t ttl = ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_lock(&ctx->state_lock);
    snprintf(path, sizeof(path), "%s", ctx->cfg.hub_port_file);
    ttl = ctx->cfg.hub_ttl_sec ? ctx->cfg.hub_ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC;
    ble_mutex_unlock(&ctx->state_lock);
    if (path[0] == '\0') {
        if (out) memset(out, 0, sizeof(*out));
        if (out_transient_empty) *out_transient_empty = false;
        return false;
    }
    return ble_hub_probe_detail(path, 0u, ttl, out, out_transient_empty);
}

/* Caller MUST hold adv_lock and MUST NOT hold state_lock. */
static int ble_hub_send_sync_locked(iccoa_ble_hci_t *ctx, bool log_info) {
    iccoa_ble_wifi_creds_t wifi;
    uint8_t car_id[6];
    bool has_car_id = false;
    bool paused = false;
    bool active = true;
    ble_sock_t sock = BLE_INVALID_SOCK;
    uint16_t hub_port = 0u;
    uint16_t reply_port = 0u;
    char trusted_snap[ICCOA_BLE_MAX_TRUSTED_IDS][ICCOA_BLE_TRUSTED_ID_MAX_LEN];
    size_t trusted_cnt = 0u;

    ble_mutex_lock(&ctx->state_lock);
    if (ctx->stats.active_mode != ICCOA_BLE_MODE_BT_HUB ||
        ctx->hub_sock == BLE_INVALID_SOCK || ctx->hub_port == 0u) {
        ble_mutex_unlock(&ctx->state_lock);
        return ICCOA_ERR_NOT_FOUND;
    }
    wifi        = ctx->cfg.wifi;
    has_car_id  = ctx->cfg.has_car_id_override;
    memcpy(car_id, ctx->stats.active_car_id, 6u);
    paused      = ctx->stats.adv_paused;
    active      = !ctx->shutting_down;
    sock        = ctx->hub_sock;
    hub_port    = ctx->hub_port;
    reply_port  = ctx->hub_reply_port;
    trusted_cnt = ICCOA_MIN(ctx->trusted_id_count, (size_t)ICCOA_BLE_MAX_TRUSTED_IDS);
    if (trusted_cnt > 0u) {
        memcpy(trusted_snap, ctx->trusted_ids, trusted_cnt * sizeof(trusted_snap[0]));
    }
    ble_mutex_unlock(&ctx->state_lock);

    const char *trusted_ptrs[ICCOA_BLE_MAX_TRUSTED_IDS];
    for (size_t i = 0u; i < trusted_cnt; i++) {
        trusted_ptrs[i] = trusted_snap[i];
    }

    char jbuf[2048];
    int jlen = iccoa_ble_hub_build_sync_json_ex(&wifi, car_id, has_car_id,
                                                reply_port, active, paused,
                                                trusted_ptrs, trusted_cnt,
                                                jbuf, sizeof(jbuf));
    if (jlen <= 0) {
        ICCOA_LOGE(TAG, "BT Hub iccoa_sync JSON build failed (rc=%d)", jlen);
        return jlen;
    }

    int rc = ble_sock_sendto_loopback(sock, hub_port, jbuf, (size_t)jlen);
    uint64_t now_ms = iccoa_monotonic_ms();

    ble_mutex_lock(&ctx->state_lock);
    ctx->last_hub_sync_ms = now_ms;
    if (rc == ICCOA_OK) {
        ctx->hub_sync_dirty = false;
        ctx->stats.hub_syncs_tx++;
    }
    ble_mutex_unlock(&ctx->state_lock);

    uint16_t log_freq = wifi.freq_mhz ? wifi.freq_mhz : iccoa_ble_wifi_channel_to_freq(wifi.channel);
    if (log_freq == 0u) log_freq = 5745u;
    uint16_t log_port = wifi.port ? wifi.port : ICCOA_PORT_AUTH;
    /* Privacy guard: NEVER log plaintext psk or serialized iccoa_sync JSON! */
    if (rc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "BT Hub TX iccoa_sync -> 127.0.0.1:%u failed (rc=%d)",
                   (unsigned)hub_port, rc);
    } else if (log_info) {
        ICCOA_LOGI(TAG, "BT Hub TX iccoa_sync -> 127.0.0.1:%u (reply_port=%u active=%d paused=%d ssid=\"%s\" freq=%u port=\"%u\" psk_len=%u trusted=%u)",
                   (unsigned)hub_port, (unsigned)reply_port, active ? 1 : 0, paused ? 1 : 0,
                   wifi.ssid, (unsigned)log_freq, (unsigned)log_port, (unsigned)strlen(wifi.psk),
                   (unsigned)trusted_cnt);
    } else {
        ICCOA_LOGD(TAG, "BT Hub TX iccoa_sync heartbeat -> 127.0.0.1:%u (reply_port=%u paused=%d ssid=\"%s\" psk_len=%u trusted=%u)",
                   (unsigned)hub_port, (unsigned)reply_port, paused ? 1 : 0,
                   wifi.ssid, (unsigned)strlen(wifi.psk), (unsigned)trusted_cnt);
    }
    return rc;
}

/* Caller MUST hold adv_lock and MUST NOT hold state_lock. */
static void ble_release_direct_usb_locked(iccoa_ble_hci_t *ctx) {
    ble_mutex_lock(&ctx->state_lock);
    iccoa_ble_mode_t prev_mode = ctx->stats.active_mode;
    bool was_inited  = ctx->stats.initialized;
    bool was_conn    = ctx->connected;
    uint16_t conn_h  = ctx->conn_handle;
    ble_mutex_unlock(&ctx->state_lock);

    if (prev_mode == ICCOA_BLE_MODE_DIRECT_USB && was_inited &&
        ctx->transport.ops && ctx->transport.ops->send_cmd &&
        (!ctx->transport.ops->is_ready || ctx->transport.ops->is_ready(ctx->transport.impl))) {
        uint8_t st = 0;
        if (was_conn && conn_h != 0xFFFFu) {
            uint8_t disc[3];
            iccoa_wr_le16(disc, conn_h);
            disc[2] = 0x13u;
            (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_DISCONNECT, disc, 3u, NULL, NULL, &st);
        }
        (void)ble_hci_set_adv_enable_hw(ctx, false);
    }

    /* Unconditionally invoke transport release() idempotently (iccoa_ble_usb_stop() is idempotent)
     * so even an untracked/pre-started direct USB handle in NONE state is guaranteed to detach. */
    if (ctx->transport.ops && ctx->transport.ops->release) {
        ctx->transport.ops->release(ctx->transport.impl);
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->transport_acquired = false;
    ctx->stats.initialized  = false;
    if (ctx->stats.active_mode == ICCOA_BLE_MODE_DIRECT_USB) {
        ctx->stats.active_mode = ICCOA_BLE_MODE_NONE;
    }
    ble_reset_session_queues_locked(ctx);
    ble_mutex_unlock(&ctx->state_lock);
}

/* Caller MUST hold adv_lock and MUST NOT hold state_lock. */
static int ble_hub_enter_locked(iccoa_ble_hci_t *ctx, const iccoa_ble_hub_info_t *hinfo) {
    if (!ctx || !hinfo || hinfo->port == 0u) {
        return ICCOA_ERR_INVAL;
    }

    ble_mutex_lock(&ctx->state_lock);
    iccoa_ble_mode_t prev_mode = ctx->stats.active_mode;
    bool was_acquired          = ctx->transport_acquired;
    uint16_t pref_reply_port   = ctx->cfg.hub_reply_port;
    ble_sock_t existing_sock   = ctx->hub_sock;
    ble_mutex_unlock(&ctx->state_lock);

    /* Guarantee zero EBUSY USB conflict: unconditionally invoke idempotent direct USB release
     * BEFORE entering Hub mode whenever transport release() is available (even from NONE state). */
    if (prev_mode == ICCOA_BLE_MODE_DIRECT_USB || was_acquired) {
        ICCOA_LOGI(TAG, "BT Hub online (127.0.0.1:%u) -> gracefully releasing direct RTL8761B USB handle",
                   (unsigned)hinfo->port);
        ble_release_direct_usb_locked(ctx);
    } else if (ctx->transport.ops && ctx->transport.ops->release) {
        ble_release_direct_usb_locked(ctx);
    }

    uint16_t actual_reply_port = 0u;
    ble_sock_t s = existing_sock;
    if (s == BLE_INVALID_SOCK) {
        s = ble_sock_open_udp_loopback(pref_reply_port, &actual_reply_port);
        if (s == BLE_INVALID_SOCK) {
            ICCOA_LOGE(TAG, "BT Hub client failed to bind local UDP reply port (pref=%u)",
                       (unsigned)pref_reply_port);
            return ICCOA_ERR_IO;
        }
    } else {
        ble_mutex_lock(&ctx->state_lock);
        actual_reply_port = ctx->hub_reply_port;
        ble_mutex_unlock(&ctx->state_lock);
    }

    uint64_t now_ms = iccoa_monotonic_ms();
    ble_mutex_lock(&ctx->state_lock);
    ctx->shutting_down         = false;
    ctx->hub_sock              = s;
    ctx->hub_port              = hinfo->port;
    ctx->hub_reply_port        = actual_reply_port;
    ctx->hub_sync_dirty        = true;
    ctx->last_hub_probe_ms     = now_ms;
    ctx->last_hub_file_ok_ms   = now_ms;
    ctx->stats.active_mode     = ICCOA_BLE_MODE_BT_HUB;
    ctx->stats.hub_mode_active = true;
    ctx->stats.hub_ready       = false;
    ctx->stats.hub_port        = hinfo->port;
    ctx->stats.hub_reply_port  = actual_reply_port;
    ctx->stats.initialized     = true;
    ctx->stats.adv_enabled     = false;
    if (hinfo->has_bt_mac) {
        memcpy(ctx->stats.bd_addr_lsb, hinfo->bt_mac_lsb, 6u);
        ctx->has_bd_addr = true;
        if (!ctx->cfg.has_car_id_override) {
            for (int i = 0; i < 6; i++) {
                ctx->stats.active_car_id[i] = hinfo->bt_mac_lsb[5 - i];
            }
        }
    }
    if (prev_mode == ICCOA_BLE_MODE_DIRECT_USB) {
        ctx->stats.mode_switches++;
    }
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "Entered Shared BT Hub Proxy mode (hub=127.0.0.1:%u local_udp=127.0.0.1:%u bt_mac=%s)",
               (unsigned)hinfo->port, (unsigned)actual_reply_port,
               hinfo->has_bt_mac ? hinfo->bt_mac : "pending");

    (void)ble_hub_send_sync_locked(ctx, true);
    return ICCOA_OK;
}

/* Caller MUST hold adv_lock and MUST NOT hold state_lock. */
static void ble_hub_exit_locked(iccoa_ble_hci_t *ctx, bool send_unregister, bool count_switch) {
    ble_mutex_lock(&ctx->state_lock);
    ble_sock_t sock   = ctx->hub_sock;
    uint16_t hub_port = ctx->hub_port;
    bool was_hub      = (ctx->stats.active_mode == ICCOA_BLE_MODE_BT_HUB || ctx->stats.hub_mode_active);
    ble_mutex_unlock(&ctx->state_lock);

    if (send_unregister && sock != BLE_INVALID_SOCK && hub_port != 0u) {
        static const char k_unreg[] = "{\"cmd\":\"iccoa_unregister\"}";
        int urc = ble_sock_sendto_loopback(sock, hub_port, k_unreg, sizeof(k_unreg) - 1u);
        if (urc == ICCOA_OK) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->stats.hub_unregisters_tx++;
            ble_mutex_unlock(&ctx->state_lock);
            ICCOA_LOGI(TAG, "BT Hub TX iccoa_unregister -> 127.0.0.1:%u", (unsigned)hub_port);
        }
    }

    ble_mutex_lock(&ctx->state_lock);
    ble_sock_close(&ctx->hub_sock);
    ctx->hub_port              = 0u;
    ctx->hub_reply_port        = 0u;
    ctx->hub_sync_dirty        = false;
    ctx->stats.hub_mode_active = false;
    ctx->stats.hub_ready       = false;
    ctx->stats.hub_port        = 0u;
    ctx->stats.hub_reply_port  = 0u;
    ctx->stats.initialized     = false;
    ctx->stats.adv_enabled     = false;
    ctx->stats.active_mode     = ICCOA_BLE_MODE_NONE;
    ble_reset_session_queues_locked(ctx);
    if (was_hub && count_switch) {
        ctx->stats.mode_switches++;
    }
    ble_mutex_unlock(&ctx->state_lock);
}

static void ble_hub_handle_dgram(iccoa_ble_hci_t *ctx, const char *dgram, size_t dlen) {
    char evt[32];
    bool ok = false;
    bool ready = false;
    char bt_mac[32];
    char pin[64];
    char peer_bt_mac[32];
    char client_json[ICCOA_BLE_MAX_JSON_LEN];

    if (iccoa_ble_hub_parse_event_json(dgram, dlen,
                                       evt, sizeof(evt),
                                       &ok, &ready,
                                       bt_mac, sizeof(bt_mac),
                                       pin, sizeof(pin),
                                       peer_bt_mac, sizeof(peer_bt_mac),
                                       client_json, sizeof(client_json)) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "BT Hub RX malformed JSON datagram (%u B)", (unsigned)dlen);
        return;
    }

    if (strcmp(evt, "ack") == 0) {
        uint8_t mac_msb[6], mac_lsb[6];
        char mac_norm[18];
        bool mac_ok = (bt_mac[0] != '\0' && ble_parse_mac_str(bt_mac, mac_msb, mac_lsb, mac_norm));
        bool hub_ready_now = (ok && ready);
        bool prev_ready = false;

        ble_mutex_lock(&ctx->state_lock);
        prev_ready = ctx->stats.hub_ready;
        ctx->stats.hub_acks_rx++;
        ctx->last_hub_ack_ms  = iccoa_monotonic_ms();
        ctx->stats.hub_ready  = hub_ready_now;
        ctx->stats.adv_enabled = (hub_ready_now && !ctx->stats.adv_paused && !ctx->shutting_down);
        if (mac_ok) {
            memcpy(ctx->stats.bd_addr_lsb, mac_lsb, 6u);
            ctx->has_bd_addr = true;
            if (!ctx->cfg.has_car_id_override) {
                memcpy(ctx->stats.active_car_id, mac_msb, 6u);
            }
        }
        ble_mutex_unlock(&ctx->state_lock);

        if (hub_ready_now && !prev_ready) {
            ICCOA_LOGI(TAG, "BT Hub ACK ready=1 ok=%d bt_mac=%s",
                       ok ? 1 : 0, mac_ok ? mac_norm : "n/a");
        } else {
            ICCOA_LOGD(TAG, "BT Hub ACK ok=%d ready=%d bt_mac=%s",
                       ok ? 1 : 0, ready ? 1 : 0, mac_ok ? mac_norm : "n/a");
        }
        return;
    }

    if (strcmp(evt, "client_info") == 0) {
        iccoa_ble_client_info_t cinfo;
        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.band = 1;
        cinfo.type = ICCOA_BLE_WIFI_TYPE_SOFTAP;
        if (client_json[0] != '\0') {
            (void)iccoa_ble_parse_client_info_json(client_json, strlen(client_json), &cinfo);
        }
        if (pin[0] != '\0' &&
            (cinfo.pin_or_auth[0] == '\0' || (cinfo.pin_or_auth[0] == '{' && pin[0] != '{'))) {
            snprintf(cinfo.pin_or_auth, sizeof(cinfo.pin_or_auth), "%s", pin);
        }
        if (peer_bt_mac[0] != '\0' && cinfo.mac[0] == '\0') {
            snprintf(cinfo.mac, sizeof(cinfo.mac), "%s", peer_bt_mac);
        }

        iccoa_ble_hci_callbacks_t cbs;
        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.hub_client_infos_rx++;
        ctx->stats.client_writes_rx++;
        cbs = ctx->cbs;
        ble_mutex_unlock(&ctx->state_lock);

        const char *raw_ptr = (client_json[0] != '\0') ? client_json : dgram;
        size_t raw_len      = (client_json[0] != '\0') ? strlen(client_json) : dlen;

        ICCOA_LOGI(TAG, "BT Hub RX client_info: model='%s' name='%s' peer_bt='%s' band=%d type=%d pin=%s",
                   cinfo.model, cinfo.name,
                   peer_bt_mac[0] ? peer_bt_mac : cinfo.mac,
                   (int)cinfo.band, (int)cinfo.type,
                   (cinfo.pin_or_auth[0] != '\0') ? "SET" : "none");

        if (cbs.on_client_info) {
            cbs.on_client_info(cbs.user, &cinfo, raw_ptr, raw_len);
        }
    }
}

/* ============================================================================
 * 11. Public Engine Lifecycle, Polling, Worker Thread & Runtime Controls
 * ============================================================================ */

iccoa_ble_hci_t *iccoa_ble_hci_create(iccoa_hci_transport_t transport,
                                      const iccoa_ble_hci_config_t *cfg,
                                      const iccoa_ble_hci_callbacks_t *cbs) {
    iccoa_ble_hci_t *ctx = (iccoa_ble_hci_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->transport = transport;
    if (cfg) {
        ctx->cfg = *cfg;
    } else {
        iccoa_ble_hci_config_init_defaults(&ctx->cfg);
    }
    if (!iccoa_wifi_pin_is_valid(ctx->cfg.wifi.wifi_pin)) {
        snprintf(ctx->cfg.wifi.wifi_pin, sizeof(ctx->cfg.wifi.wifi_pin), "%s", ICCOA_DEFAULT_WIFI_PIN);
    }
    if (cbs) {
        ctx->cbs = *cbs;
    }
    ble_mutex_init(&ctx->adv_lock);
    ble_mutex_init(&ctx->cmd_lock);
    ble_mutex_init(&ctx->state_lock);

    ctx->hub_sock           = BLE_INVALID_SOCK;
    ctx->conn_handle        = 0xFFFFu;
    ctx->att_mtu            = ICCOA_BLE_ATT_DEFAULT_MTU;
    ctx->controller_acl_mtu = 27u;
    ctx->le_acl_max_pkts    = ICCOA_BLE_ACL_DEFAULT_MAX_PKTS;
    ctx->le_acl_inflight    = 0u;
    ctx->adv_serial         = 1u;
    ctx->stats.conn_handle        = 0xFFFFu;
    ctx->stats.att_mtu            = ICCOA_BLE_ATT_DEFAULT_MTU;
    ctx->stats.controller_acl_mtu = 27u;
    ctx->stats.le_acl_max_pkts    = ICCOA_BLE_ACL_DEFAULT_MAX_PKTS;
    ctx->stats.le_acl_tx_window   = ble_effective_le_acl_window(ctx->le_acl_max_pkts);
    ctx->stats.le_acl_inflight    = 0u;
    ctx->stats.adv_paused         = ctx->cfg.start_paused;
    ctx->stats.adv_tx_power_dbm = 0;
    ctx->stats.active_mode  = ICCOA_BLE_MODE_NONE;

    if (ctx->cfg.has_car_id_override) {
        memcpy(ctx->stats.active_car_id, ctx->cfg.car_id, 6u);
    }
    return ctx;
}

void iccoa_ble_hci_destroy(iccoa_ble_hci_t *ctx) {
    if (!ctx) return;
    iccoa_ble_hci_stop(ctx);
    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    ble_sock_close(&ctx->hub_sock);
    ble_mutex_unlock(&ctx->state_lock);
    ble_mutex_unlock(&ctx->adv_lock);
    ble_mutex_destroy(&ctx->state_lock);
    ble_mutex_destroy(&ctx->cmd_lock);
    ble_mutex_destroy(&ctx->adv_lock);
    free(ctx);
}

int iccoa_ble_hci_init(iccoa_ble_hci_t *ctx) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }

    /* 0. Always check Shared BT Hub FIRST before ever touching direct USB 0BDA:8771! */
    iccoa_ble_hub_info_t hinfo;
    if (ble_hub_probe_ctx(ctx, &hinfo, NULL)) {
        ble_mutex_lock(&ctx->adv_lock);
        int hrc = ble_hub_enter_locked(ctx, &hinfo);
        ble_mutex_unlock(&ctx->adv_lock);
        return hrc;
    }

    /* Hub is absent/expired -> Standalone Direct USB-HCI mode (100% v2.0.0 parity!) */
    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    bool need_hub_exit = (ctx->stats.active_mode == ICCOA_BLE_MODE_BT_HUB ||
                          ctx->hub_sock != BLE_INVALID_SOCK);
    bool acq_now       = ctx->transport_acquired;
    ble_mutex_unlock(&ctx->state_lock);
    if (need_hub_exit) {
        ble_hub_exit_locked(ctx, false, false);
    }
    ble_mutex_unlock(&ctx->adv_lock);

    if (!ctx->transport.ops || !ctx->transport.ops->send_cmd || !ctx->transport.ops->recv_evt) {
        return ICCOA_ERR_INVAL;
    }
    if (ctx->transport.ops->acquire && !acq_now) {
        int arc = ctx->transport.ops->acquire(ctx->transport.impl);
        if (arc == ICCOA_OK) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->transport_acquired = true;
            ble_mutex_unlock(&ctx->state_lock);
        } else if (arc == ICCOA_ERR_AGAIN) {
            /* Hub came online right as we tried to acquire USB -> re-probe Hub immediately! */
            if (ble_hub_probe_ctx(ctx, &hinfo, NULL)) {
                ble_mutex_lock(&ctx->adv_lock);
                int hrc = ble_hub_enter_locked(ctx, &hinfo);
                ble_mutex_unlock(&ctx->adv_lock);
                return hrc;
            }
            return arc;
        } else {
            return arc;
        }
    }
    if (ctx->transport.ops->is_ready && !ctx->transport.ops->is_ready(ctx->transport.impl)) {
        return ICCOA_ERR_NOT_FOUND;
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->shutting_down          = false;
    ctx->stats.initialized      = false;
    ctx->stats.hub_mode_active  = false;
    ctx->stats.hub_ready        = false;
    ctx->stats.active_mode      = ICCOA_BLE_MODE_NONE;
    ble_reset_session_queues_locked(ctx);
    ble_mutex_unlock(&ctx->state_lock);

    uint8_t st = 0;

    /* 1. HCI_Reset (0x0C03) */
    int rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_RESET, NULL, 0u, NULL, NULL, &st);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "HCI_Reset (0x0C03) failed: rc=%d st=0x%02x", rc, (unsigned)st);
        return rc;
    }

    /* 2. HCI_Read_Local_Version_Info (0x1001) */
    uint8_t ver_rsp[16];
    size_t ver_len = sizeof(ver_rsp);
    rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_READ_LOCAL_VER, NULL, 0u, ver_rsp, &ver_len, &st);
    if (rc != ICCOA_OK || ver_len < 9u) {
        ICCOA_LOGE(TAG, "HCI_Read_Local_Version_Info (0x1001) failed: rc=%d len=%u",
                   rc, (unsigned)ver_len);
        return (rc != ICCOA_OK) ? rc : ICCOA_ERR_PROTO;
    }
    uint8_t  hci_ver    = ver_rsp[1];
    uint16_t hci_rev    = iccoa_rd_le16(ver_rsp + 2u);
    uint8_t  lmp_ver    = ver_rsp[4];
    uint16_t manuf      = iccoa_rd_le16(ver_rsp + 5u);
    uint16_t lmp_subver = iccoa_rd_le16(ver_rsp + 7u);

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.manufacturer       = manuf;
    ctx->stats.lmp_subver_initial = lmp_subver;
    ctx->stats.lmp_subver_active  = lmp_subver;
    ctx->stats.fw_patched_this_boot = false;
    ctx->stats.fw_frags_sent        = 0u;
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "Controller Version: hci=%u(rev=0x%04x) lmp=%u manuf=0x%04x lmp_subver=0x%04x",
               (unsigned)hci_ver, (unsigned)hci_rev, (unsigned)lmp_ver,
               (unsigned)manuf, (unsigned)lmp_subver);

    /* 3. Realtek RTL8761B conditional EPATCH loader:
     *    - lmp_subver == 0x8761 -> cold-boot bare ROM -> download EPATCH via 0xFC20
     *    - lmp_subver != 0x8761 (e.g. 0x64CD after warm restart) -> skip duplicate download! */
    if (lmp_subver == ICCOA_RTL_LMP_SUBVER_8761_ROM) {
        rc = ble_rtl8761b_download_epatch(ctx);
        if (rc != ICCOA_OK) {
            return rc;
        }
    } else {
        ICCOA_LOGI(TAG, "RTL8761B already patched (lmp_subver=0x%04x != 0x8761); skipping EPATCH download",
                   (unsigned)lmp_subver);
    }

    /* 4. HCI_Read_BD_ADDR (0x1009) */
    uint8_t bd_rsp[8];
    size_t bd_len = sizeof(bd_rsp);
    rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_READ_BD_ADDR, NULL, 0u, bd_rsp, &bd_len, &st);
    if (rc != ICCOA_OK || bd_len < 7u) {
        ICCOA_LOGE(TAG, "HCI_Read_BD_ADDR (0x1009) failed: rc=%d len=%u", rc, (unsigned)bd_len);
        return (rc != ICCOA_OK) ? rc : ICCOA_ERR_PROTO;
    }

    ble_mutex_lock(&ctx->state_lock);
    memcpy(ctx->stats.bd_addr_lsb, bd_rsp + 1u, 6u);
    if (ctx->cfg.has_car_id_override) {
        memcpy(ctx->stats.active_car_id, ctx->cfg.car_id, 6u);
    } else {
        /* Canonical MSB-first MAC order for ICCOA car_id */
        for (int i = 0; i < 6; i++) {
            ctx->stats.active_car_id[i] = bd_rsp[1u + (5 - i)];
        }
    }
    uint8_t cid_snap[6];
    memcpy(cid_snap, ctx->stats.active_car_id, 6u);
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "RTL8761B BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x | ICCOA car_id=%02x:%02x:%02x:%02x:%02x:%02x (%s)",
               bd_rsp[6], bd_rsp[5], bd_rsp[4], bd_rsp[3], bd_rsp[2], bd_rsp[1],
               cid_snap[0], cid_snap[1], cid_snap[2], cid_snap[3], cid_snap[4], cid_snap[5],
               ctx->cfg.has_car_id_override ? "OEM BT override" : "dongle BD_ADDR");

    /* 5. Enable required HCI & LE events + Dual-mode LE Host Supported.
     *    Mask out bit 5 (0x20: LE_Remote_Connection_Parameter_Request) so controller
     *    handles LL connection parameter requests locally (0x7F -> 0x5F), while retaining
     *    bit 6 (0x40: LE_Data_Length_Change) & bit 2 (0x04: LE_Connection_Update_Complete). */
    static const uint8_t k_evt_mask[8]    = { 0xFF, 0xFF, 0xFB, 0xFF, 0x07, 0xF8, 0xBF, 0x3D };
    static const uint8_t k_le_host_sup[2] = { 0x01, 0x00 };
    static const uint8_t k_le_evt_mask[8] = { 0x5F, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_SET_EVENT_MASK, k_evt_mask, 8u, NULL, NULL, &st);
    (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_WRITE_LE_HOST_SUPP, k_le_host_sup, 2u, NULL, NULL, &st);
    (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_SET_EVENT_MASK, k_le_evt_mask, 8u, NULL, NULL, &st);

    /* 6. Query LE/BR ACL buffer sizes for accurate ACL fragmentation & 0x13 credit flow control */
    uint16_t le_mtu_raw  = 0u;
    uint16_t le_pkts_raw = 0u;
    uint16_t br_mtu      = 0u;
    uint16_t br_pkts     = 0u;
    uint8_t  buf_rsp[16];
    size_t   buf_len = sizeof(buf_rsp);
    if (hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_READ_BUF_SIZE, NULL, 0u, buf_rsp, &buf_len, &st) == ICCOA_OK &&
        buf_len >= 4u) {
        le_mtu_raw  = iccoa_rd_le16(buf_rsp + 1u);
        le_pkts_raw = (uint16_t)buf_rsp[3];
    }
    buf_len = sizeof(buf_rsp);
    if (hci_cmd_sync(ctx, ICCOA_HCI_OP_READ_BUFFER_SIZE, NULL, 0u, buf_rsp, &buf_len, &st) == ICCOA_OK &&
        buf_len >= 8u) {
        br_mtu  = iccoa_rd_le16(buf_rsp + 1u);
        br_pkts = iccoa_rd_le16(buf_rsp + 4u);
    }

    /* Per BT Core Spec Vol 2 Part E §7.8.2: if LE_ACL_Data_Packet_Length == 0 or
     * Total_Num_LE_ACL_Data_Packets == 0, controller shares BR/EDR ACL buffers -> fall back
     * to Read_Buffer_Size (0x1005), with conservative defaults (27B / 4 pkts) if unavailable. */
    uint16_t acl_mtu = 27u;
    uint16_t le_max_pkts = ICCOA_BLE_ACL_DEFAULT_MAX_PKTS;
    if (le_mtu_raw == 0u || le_pkts_raw == 0u) {
        acl_mtu = (le_mtu_raw >= 27u) ? le_mtu_raw : ((br_mtu >= 27u) ? br_mtu : 27u);
        le_max_pkts = (le_pkts_raw > 0u) ? le_pkts_raw
                                         : ((br_pkts > 0u) ? br_pkts : ICCOA_BLE_ACL_DEFAULT_MAX_PKTS);
        ICCOA_LOGD(TAG, "LE_Read_Buffer_Size shared/zero (raw le_mtu=%u le_pkts=%u) -> fallback to eff le_mtu=%u le_pkts=%u (br_mtu=%u br_pkts=%u)",
                   (unsigned)le_mtu_raw, (unsigned)le_pkts_raw,
                   (unsigned)acl_mtu, (unsigned)le_max_pkts,
                   (unsigned)br_mtu, (unsigned)br_pkts);
    } else {
        acl_mtu     = (le_mtu_raw >= 27u) ? le_mtu_raw : 27u;
        le_max_pkts = le_pkts_raw;
    }

    /* 6b. Optional LE_Write_Suggested_Default_Data_Length (0x2024, 251B / 2120us);
     *     ignore cleanly if unsupported (HCI TX still fragments strictly by acl_mtu + 0x13 flow control). */
    uint8_t dle_params[4];
    iccoa_wr_le16(dle_params + 0u, 251u);
    iccoa_wr_le16(dle_params + 2u, 2120u);
    st = 0;
    int dle_rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_WRITE_SUG_DEF_DL, dle_params, 4u, NULL, NULL, &st);
    if (dle_rc == ICCOA_OK) {
        ICCOA_LOGI(TAG, "LE_Write_Suggested_Default_Data_Length (0x2024: 251B/2120us) accepted");
    } else {
        ICCOA_LOGD(TAG, "LE_Write_Suggested_Default_Data_Length (0x2024) ignored (rc=%d st=0x%02x)",
                   dle_rc, (unsigned)st);
    }

    /* 7. Read LE Advertising Channel TX Power (best-effort) */
    int8_t adv_tx_pwr = 0;
    uint8_t pwr_rsp[4];
    size_t pwr_len = sizeof(pwr_rsp);
    if (hci_cmd_sync(ctx, ICCOA_HCI_OP_LE_READ_ADV_TXPWR, NULL, 0u, pwr_rsp, &pwr_len, &st) == ICCOA_OK &&
        pwr_len >= 2u) {
        adv_tx_pwr = (int8_t)pwr_rsp[1];
    }

    uint16_t le_win = ble_effective_le_acl_window(le_max_pkts);

    ble_mutex_lock(&ctx->state_lock);
    ctx->controller_acl_mtu       = acl_mtu;
    ctx->le_acl_max_pkts          = le_max_pkts;
    ctx->br_acl_mtu               = br_mtu;
    ctx->br_acl_max_pkts          = br_pkts;
    ctx->le_acl_inflight          = 0u;
    ctx->union_ntf_pending_ack    = false;
    ctx->union_ntf_frags          = 0u;
    ctx->stats.controller_acl_mtu = acl_mtu;
    ctx->stats.le_acl_max_pkts    = le_max_pkts;
    ctx->stats.le_acl_tx_window   = le_win;
    ctx->stats.br_acl_mtu         = br_mtu;
    ctx->stats.br_acl_max_pkts    = br_pkts;
    ctx->stats.le_acl_inflight    = 0u;
    ctx->stats.adv_tx_power_dbm   = adv_tx_pwr;
    ble_mutex_unlock(&ctx->state_lock);

    ICCOA_LOGI(TAG, "BLE Controller ready: le_mtu=%u le_pkts=%u le_win=%u br_mtu=%u br_pkts=%u adv_tx_pwr=%d dBm rssi_gate=%d dBm",
               (unsigned)acl_mtu, (unsigned)le_max_pkts, (unsigned)le_win,
               (unsigned)br_mtu, (unsigned)br_pkts,
               (int)adv_tx_pwr, (int)ctx->cfg.rssi_threshold);

    /* 8. Program ICCOA 0xFCFB ADV Data + 0x0002 ScanRsp and start advertising (unless paused).
     *    Hold adv_lock across ADV setup & mark initialized=true ONLY after full success so
     *    transient ADV failures are retried cleanly by ble_worker_body() without TOCTOU races. */
    ble_mutex_lock(&ctx->adv_lock);
    rc = ble_hci_program_adv_payloads(ctx);
    if (rc != ICCOA_OK) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.initialized = false;
        ctx->stats.adv_enabled = false;
        ble_mutex_unlock(&ctx->state_lock);
        ble_mutex_unlock(&ctx->adv_lock);
        return rc;
    }

    ble_mutex_lock(&ctx->state_lock);
    bool should_en = (!ctx->stats.adv_paused && !ctx->connected && !ctx->shutting_down);
    ble_mutex_unlock(&ctx->state_lock);

    if (should_en) {
        rc = ble_hci_set_adv_enable_hw(ctx, true);
        if (rc != ICCOA_OK) {
            ICCOA_LOGE(TAG, "LE_Set_Adv_Enable(1) failed: rc=%d", rc);
            ble_mutex_lock(&ctx->state_lock);
            ctx->stats.initialized = false;
            ctx->stats.adv_enabled = false;
            ble_mutex_unlock(&ctx->state_lock);
            ble_mutex_unlock(&ctx->adv_lock);
            return rc;
        }
        ICCOA_LOGI(TAG, "ICCOA 0xFCFB BLE advertising started (name=\"%s\", ssid=\"%s\", freq=%u)",
                   ctx->cfg.wifi.car_name, ctx->cfg.wifi.ssid, (unsigned)ctx->cfg.wifi.freq_mhz);
    } else {
        ICCOA_LOGI(TAG, "ICCOA BLE initialized in PAUSED state (advertising disabled)");
    }

    ble_mutex_lock(&ctx->state_lock);
    ctx->has_bd_addr           = true;
    ctx->last_hub_probe_ms     = iccoa_monotonic_ms();
    ctx->stats.active_mode     = ICCOA_BLE_MODE_DIRECT_USB;
    ctx->stats.hub_mode_active = false;
    ctx->stats.initialized     = true;
    ble_mutex_unlock(&ctx->state_lock);
    ble_mutex_unlock(&ctx->adv_lock);

    return ICCOA_OK;
}

static int ble_hub_poll_once(iccoa_ble_hci_t *ctx, uint32_t timeout_ms) {
    uint64_t now_ms = iccoa_monotonic_ms();

    ble_mutex_lock(&ctx->state_lock);
    uint64_t last_probe   = ctx->last_hub_probe_ms;
    uint64_t last_file_ok = ctx->last_hub_file_ok_ms;
    uint64_t last_sync    = ctx->last_hub_sync_ms;
    bool     sync_dirty   = ctx->hub_sync_dirty;
    uint32_t sync_intv    = ctx->cfg.hub_sync_interval_ms
                            ? ctx->cfg.hub_sync_interval_ms
                            : ICCOA_BLE_BT_HUB_SYNC_INTERVAL_MS;
    ble_sock_t sock       = ctx->hub_sock;
    uint16_t cur_hub_port = ctx->hub_port;
    ble_mutex_unlock(&ctx->state_lock);

    if (sock == BLE_INVALID_SOCK) {
        return ICCOA_ERR_NOT_FOUND;
    }

    /* 1. Periodically verify BT Hub heartbeat freshness (<= 8s TTL) */
    if (last_probe == 0u || now_ms < last_probe ||
        (now_ms - last_probe) >= ICCOA_BLE_BT_HUB_PROBE_INTERVAL_MS) {
        iccoa_ble_hub_info_t hinfo;
        bool transient_empty = false;
        bool alive = ble_hub_probe_ctx(ctx, &hinfo, &transient_empty);
        if (!alive && transient_empty) {
            /* Guard against QNX /tmp RAMFS O_TRUNC microsecond write race */
            iccoa_sleep_ms(5u);
            alive = ble_hub_probe_ctx(ctx, &hinfo, &transient_empty);
        }

        if (alive) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->last_hub_probe_ms   = now_ms;
            ctx->last_hub_file_ok_ms = now_ms;
            if (hinfo.port != 0u && hinfo.port != cur_hub_port) {
                ctx->hub_port       = hinfo.port;
                ctx->stats.hub_port = hinfo.port;
                ctx->hub_sync_dirty = true;
                sync_dirty          = true;
            }
            if (hinfo.has_bt_mac) {
                memcpy(ctx->stats.bd_addr_lsb, hinfo.bt_mac_lsb, 6u);
                ctx->has_bd_addr = true;
                if (!ctx->cfg.has_car_id_override) {
                    for (int i = 0; i < 6; i++) {
                        ctx->stats.active_car_id[i] = hinfo.bt_mac_lsb[5 - i];
                    }
                }
            }
            ble_mutex_unlock(&ctx->state_lock);
        } else if (transient_empty && now_ms >= last_file_ok && (now_ms - last_file_ok) < 1500u) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->last_hub_probe_ms = now_ms;
            ble_mutex_unlock(&ctx->state_lock);
        } else {
            ICCOA_LOGW(TAG, "BT Hub heartbeat absent/expired (>%us) -> exiting Hub Proxy mode",
                       (unsigned)(ctx->cfg.hub_ttl_sec ? ctx->cfg.hub_ttl_sec : ICCOA_BLE_BT_HUB_TTL_SEC));
            ble_mutex_lock(&ctx->adv_lock);
            ble_hub_exit_locked(ctx, false, true);
            ble_mutex_unlock(&ctx->adv_lock);
            return ICCOA_ERR_NOT_FOUND;
        }
    }

    /* 2. Periodic 3s (or dirty-triggered) iccoa_sync heartbeat to Hub */
    if (sync_dirty || last_sync == 0u || now_ms < last_sync || (now_ms - last_sync) >= sync_intv) {
        ble_mutex_lock(&ctx->adv_lock);
        (void)ble_hub_send_sync_locked(ctx, false);
        ble_mutex_unlock(&ctx->adv_lock);
    }

    /* 3. Receive pending ack / client_info UDP datagrams from Hub */
    int ready = ble_sock_wait_readable(sock, timeout_ms);
    if (ready < 0) {
        return ICCOA_ERR_IO;
    }
    if (ready == 0) {
        return 0;
    }

    int handled = 0;
    for (int burst = 0; burst < 8; burst++) {
        char rx_buf[2048];
        int n = ble_sock_recv_dgram(sock, rx_buf, sizeof(rx_buf) - 1u);
        if (n <= 0) {
            break;
        }
        rx_buf[n] = '\0';
        ble_hub_handle_dgram(ctx, rx_buf, (size_t)n);
        handled = 1;
    }
    return handled;
}

int iccoa_ble_hci_poll_once(iccoa_ble_hci_t *ctx, uint32_t timeout_ms) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }

    ble_mutex_lock(&ctx->state_lock);
    iccoa_ble_mode_t cur_mode = ctx->stats.active_mode;
    uint64_t last_probe       = ctx->last_hub_probe_ms;
    bool has_hub_path         = (ctx->cfg.hub_port_file[0] != '\0');
    ble_mutex_unlock(&ctx->state_lock);

    if (cur_mode == ICCOA_BLE_MODE_BT_HUB) {
        return ble_hub_poll_once(ctx, timeout_ms);
    }

    /* While in Direct USB mode, periodically detect if touareg_hicard v2.0 BT Hub came online:
     * immediately yield direct USB handle (zero EBUSY!) and switch cleanly to Hub Proxy mode. */
    if (has_hub_path) {
        uint64_t now_ms = iccoa_monotonic_ms();
        if (last_probe == 0u || now_ms < last_probe ||
            (now_ms - last_probe) >= ICCOA_BLE_BT_HUB_PROBE_INTERVAL_MS) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->last_hub_probe_ms = now_ms;
            ble_mutex_unlock(&ctx->state_lock);

            iccoa_ble_hub_info_t hinfo;
            if (ble_hub_probe_ctx(ctx, &hinfo, NULL)) {
                ble_mutex_lock(&ctx->adv_lock);
                int hrc = ble_hub_enter_locked(ctx, &hinfo);
                ble_mutex_unlock(&ctx->adv_lock);
                if (hrc == ICCOA_OK) {
                    return 1;
                }
            }
        }
    }

    if (!ctx->transport.ops) {
        return ICCOA_ERR_INVAL;
    }

    /* 1. Drain any HCI Events deferred during synchronous HCI commands first */
    uint8_t buf[1032];
    size_t def_n = ble_pop_deferred_evt(ctx, buf, sizeof(buf));
    if (def_n > 0u) {
        ble_handle_hci_event(ctx, buf, def_n);
        return 1;
    }

    /* 2. Wait for EVT or ACL readiness */
    int mask = ICCOA_HCI_POLL_EVT | ICCOA_HCI_POLL_ACL;
    uint32_t read_to = 0u;
    if (ctx->transport.ops->poll_rx) {
        mask = ctx->transport.ops->poll_rx(ctx->transport.impl, timeout_ms);
        if (mask <= 0) {
            return mask; /* 0 = timeout, <0 = transport disconnect/error */
        }
    } else {
        read_to = timeout_ms;
    }

    int handled = 0;
    if ((mask & ICCOA_HCI_POLL_EVT) && ctx->transport.ops->recv_evt) {
        /* Serialize recv_evt() with hci_cmd_sync() via cmd_lock so background worker never
         * steals 0x0E Command Complete / 0x0F Command Status from concurrent control calls.
         * Unlock BEFORE ble_handle_hci_event() to avoid any callback/auto-resume deadlock. */
        uint32_t evt_to = ctx->transport.ops->poll_rx
                        ? 0u
                        : ICCOA_MIN((read_to > 0u ? (read_to + 1u) / 2u : 0u), 20u);
        ble_mutex_lock(&ctx->cmd_lock);
        int n = ctx->transport.ops->recv_evt(ctx->transport.impl, buf, sizeof(buf), evt_to);
        ble_mutex_unlock(&ctx->cmd_lock);
        if (n < 0) return n;
        if (n > 0) {
            ble_mutex_lock(&ctx->state_lock);
            ctx->stats.hci_evts_rx++;
            ble_mutex_unlock(&ctx->state_lock);
            ble_handle_hci_event(ctx, buf, (size_t)n);
            handled = 1;
        }
    }
    if ((mask & ICCOA_HCI_POLL_ACL) && ctx->transport.ops->recv_acl) {
        int n = ctx->transport.ops->recv_acl(ctx->transport.impl, buf, sizeof(buf),
                                             (ctx->transport.ops->poll_rx || handled) ? 0u : (read_to / 2u));
        if (n < 0) return n;
        if (n > 0) {
            ble_handle_acl_packet(ctx, buf, (size_t)n);
            handled = 1;
        }
    }
    return handled;
}

static void ble_worker_body(iccoa_ble_hci_t *ctx) {
    ICCOA_LOGI(TAG, "BLE HCI background worker started");
    for (;;) {
        ble_mutex_lock(&ctx->state_lock);
        bool stop_req             = ctx->worker_stop_req;
        bool inited               = ctx->stats.initialized;
        iccoa_ble_mode_t cur_mode = ctx->stats.active_mode;
        ble_mutex_unlock(&ctx->state_lock);
        if (stop_req) {
            break;
        }

        if (!inited) {
            /* Always check Shared BT Hub FIRST before acquiring/touching direct USB! */
            iccoa_ble_hub_info_t hinfo;
            if (ble_hub_probe_ctx(ctx, &hinfo, NULL)) {
                ble_mutex_lock(&ctx->adv_lock);
                int hrc = ble_hub_enter_locked(ctx, &hinfo);
                ble_mutex_unlock(&ctx->adv_lock);
                if (hrc == ICCOA_OK) {
                    continue;
                }
                iccoa_sleep_ms(250u);
                continue;
            }

            /* Hub is not alive -> acquire direct USB transport (with failure backoff) */
            ble_mutex_lock(&ctx->state_lock);
            bool acq_now = ctx->transport_acquired;
            ble_mutex_unlock(&ctx->state_lock);
            if (ctx->transport.ops && ctx->transport.ops->acquire && !acq_now) {
                uint64_t now_ms = iccoa_monotonic_ms();
                if (ctx->last_acquire_fail_ms == 0u || now_ms < ctx->last_acquire_fail_ms ||
                    (now_ms - ctx->last_acquire_fail_ms) >= 2000u) {
                    int arc = ctx->transport.ops->acquire(ctx->transport.impl);
                    if (arc == ICCOA_OK) {
                        ble_mutex_lock(&ctx->state_lock);
                        ctx->transport_acquired   = true;
                        ctx->last_acquire_fail_ms = 0u;
                        ble_mutex_unlock(&ctx->state_lock);
                    } else if (arc == ICCOA_ERR_AGAIN) {
                        /* Hub appeared during acquire -> immediately loop to enter Hub mode */
                        continue;
                    } else {
                        ctx->last_acquire_fail_ms = now_ms;
                        iccoa_sleep_ms(200u);
                        continue;
                    }
                } else {
                    iccoa_sleep_ms(150u);
                    continue;
                }
            }

            bool ready = (ctx->transport.ops != NULL &&
                          (!ctx->transport.ops->is_ready ||
                           ctx->transport.ops->is_ready(ctx->transport.impl)));
            if (!ready) {
                iccoa_sleep_ms(100u);
                continue;
            }
            if (iccoa_ble_hci_init(ctx) != ICCOA_OK) {
                iccoa_sleep_ms(500u);
                continue;
            }
            continue;
        }

        uint32_t poll_ms = (cur_mode == ICCOA_BLE_MODE_BT_HUB)
                         ? 50u
                         : ((ctx->transport.ops && ctx->transport.ops->poll_rx) ? 100u : 20u);
        int rc = iccoa_ble_hci_poll_once(ctx, poll_ms);
        if (rc < 0) {
            if (cur_mode == ICCOA_BLE_MODE_BT_HUB) {
                ICCOA_LOGW(TAG, "BT Hub offline/lost (rc=%d); falling back to Direct RTL8761B USB-HCI mode", rc);
                iccoa_sleep_ms(50u);
            } else {
                ICCOA_LOGW(TAG, "BLE HCI transport disconnected/error (rc=%d); waiting for Hub or dongle re-attach", rc);
                ble_mutex_lock(&ctx->state_lock);
                ctx->stats.initialized = false;
                ctx->stats.active_mode = ICCOA_BLE_MODE_NONE;
                ble_reset_session_queues_locked(ctx);
                ble_mutex_unlock(&ctx->state_lock);
                iccoa_sleep_ms(250u);
            }
        }
    }
    ICCOA_LOGI(TAG, "BLE HCI background worker stopped");
}

#ifdef _WIN32
static DWORD WINAPI ble_worker_trampoline(LPVOID arg) {
    ble_worker_body((iccoa_ble_hci_t *)arg);
    return 0;
}
#else
static void *ble_worker_trampoline(void *arg) {
    ble_worker_body((iccoa_ble_hci_t *)arg);
    return NULL;
}
#endif

int iccoa_ble_hci_start(iccoa_ble_hci_t *ctx) {
    if (!ctx) return ICCOA_ERR_INVAL;
    ble_mutex_lock(&ctx->state_lock);
    if (ctx->worker_running) {
        ble_mutex_unlock(&ctx->state_lock);
        return ICCOA_OK;
    }
    ctx->worker_stop_req = false;
    ctx->worker_running  = true;
    ble_mutex_unlock(&ctx->state_lock);

#ifdef _WIN32
    ctx->worker_thread = CreateThread(NULL, 0, ble_worker_trampoline, ctx, 0, NULL);
    if (!ctx->worker_thread) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->worker_running = false;
        ble_mutex_unlock(&ctx->state_lock);
        return ICCOA_ERR_IO;
    }
#else
    if (pthread_create(&ctx->worker_thread, NULL, ble_worker_trampoline, ctx) != 0) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->worker_running = false;
        ble_mutex_unlock(&ctx->state_lock);
        return ICCOA_ERR_IO;
    }
#endif
    return ICCOA_OK;
}

void iccoa_ble_hci_stop(iccoa_ble_hci_t *ctx) {
    if (!ctx) return;
    ble_mutex_lock(&ctx->state_lock);
    bool was_running = ctx->worker_running;
    ctx->worker_stop_req = true;
    ble_mutex_unlock(&ctx->state_lock);

    if (was_running) {
#ifdef _WIN32
        WaitForSingleObject(ctx->worker_thread, INFINITE);
        CloseHandle(ctx->worker_thread);
        ctx->worker_thread = NULL;
#else
        (void)pthread_join(ctx->worker_thread, NULL);
#endif
        ble_mutex_lock(&ctx->state_lock);
        ctx->worker_running = false;
        ble_mutex_unlock(&ctx->state_lock);
    }
}

static int ble_refresh_adv_if_active(iccoa_ble_hci_t *ctx) {
    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    bool inited               = ctx->stats.initialized;
    bool conn                 = ctx->connected;
    bool shut                 = ctx->shutting_down;
    bool active               = ctx->stats.adv_enabled;
    iccoa_ble_mode_t cur_mode = ctx->stats.active_mode;
    ble_mutex_unlock(&ctx->state_lock);

    if (shut) {
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK;
    }
    if (cur_mode == ICCOA_BLE_MODE_BT_HUB) {
        int hrc = ble_hub_send_sync_locked(ctx, true);
        ble_mutex_unlock(&ctx->adv_lock);
        return hrc;
    }
    if (!inited || conn) {
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK; /* Will apply automatically on init or after disconnect */
    }
    if (active) {
        (void)ble_hci_set_adv_enable_hw(ctx, false);
    }
    int rc = ble_hci_program_adv_payloads(ctx);
    if (rc != ICCOA_OK) {
        ble_mutex_unlock(&ctx->adv_lock);
        return rc;
    }
    /* Re-check pause/connect/shutdown state right before enabling advertising */
    ble_mutex_lock(&ctx->state_lock);
    bool still_ok = (ctx->stats.initialized && !ctx->stats.adv_paused &&
                     !ctx->connected && !ctx->shutting_down);
    ble_mutex_unlock(&ctx->state_lock);
    if (still_ok) {
        rc = ble_hci_set_adv_enable_hw(ctx, true);
    }
    ble_mutex_unlock(&ctx->adv_lock);
    return rc;
}

int iccoa_ble_hci_update_wifi_creds(iccoa_ble_hci_t *ctx,
                                    const iccoa_ble_wifi_creds_t *creds) {
    if (!ctx || !creds) {
        return ICCOA_ERR_INVAL;
    }
    ble_mutex_lock(&ctx->state_lock);
    char prev_pin[16];
    snprintf(prev_pin, sizeof(prev_pin), "%s", ctx->cfg.wifi.wifi_pin);
    ctx->cfg.wifi = *creds;
    if (!iccoa_wifi_pin_is_valid(ctx->cfg.wifi.wifi_pin)) {
        snprintf(ctx->cfg.wifi.wifi_pin, sizeof(ctx->cfg.wifi.wifi_pin), "%s",
                 iccoa_wifi_pin_is_valid(prev_pin) ? prev_pin : ICCOA_DEFAULT_WIFI_PIN);
    }
    if (ctx->cfg.wifi.freq_mhz == 0u && ctx->cfg.wifi.channel > 0u) {
        ctx->cfg.wifi.freq_mhz = iccoa_ble_wifi_channel_to_freq(ctx->cfg.wifi.channel);
    }
    if (ctx->cfg.wifi.port == 0u) {
        ctx->cfg.wifi.port = ICCOA_PORT_AUTH;
    }
    if (ctx->cfg.wifi.wifi_type == 0) {
        ctx->cfg.wifi.wifi_type = ICCOA_BLE_WIFI_TYPE_SOFTAP;
    }
    ctx->adv_serial++;
    ctx->adv_dirty      = true;
    ctx->hub_sync_dirty = true;
    ble_mutex_unlock(&ctx->state_lock);

    return ble_refresh_adv_if_active(ctx);
}

int iccoa_ble_hci_set_car_id(iccoa_ble_hci_t *ctx, const uint8_t car_id_6b[6]) {
    if (!ctx || !car_id_6b) {
        return ICCOA_ERR_INVAL;
    }
    ble_mutex_lock(&ctx->state_lock);
    ctx->cfg.has_car_id_override = true;
    memcpy(ctx->cfg.car_id, car_id_6b, 6u);
    memcpy(ctx->stats.active_car_id, car_id_6b, 6u);
    ctx->adv_serial++;
    ctx->adv_dirty      = true;
    ctx->hub_sync_dirty = true;
    ble_mutex_unlock(&ctx->state_lock);

    return ble_refresh_adv_if_active(ctx);
}

int iccoa_ble_hci_set_trusted_ids(iccoa_ble_hci_t *ctx,
                                  const char *const *ids,
                                  size_t count) {
    if (!ctx || (count > 0u && !ids)) {
        return ICCOA_ERR_INVAL;
    }

    char clean[ICCOA_BLE_MAX_TRUSTED_IDS][ICCOA_BLE_TRUSTED_ID_MAX_LEN];
    size_t clean_cnt = 0u;
    memset(clean, 0, sizeof(clean));

    for (size_t i = 0u; i < count && clean_cnt < (size_t)ICCOA_BLE_MAX_TRUSTED_IDS; i++) {
        if (!ids[i] || ids[i][0] == '\0') {
            continue;
        }
        char cand[ICCOA_BLE_TRUSTED_ID_MAX_LEN];
        snprintf(cand, sizeof(cand), "%s", ids[i]);
        bool dup = false;
        for (size_t j = 0u; j < clean_cnt; j++) {
            if (strcmp(clean[j], cand) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            memcpy(clean[clean_cnt], cand, sizeof(cand));
            clean_cnt++;
        }
    }

    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    memset(ctx->trusted_ids, 0, sizeof(ctx->trusted_ids));
    if (clean_cnt > 0u) {
        memcpy(ctx->trusted_ids, clean, clean_cnt * sizeof(clean[0]));
    }
    ctx->trusted_id_count = clean_cnt;
    ctx->hub_sync_dirty   = true;
    bool shut                 = ctx->shutting_down;
    iccoa_ble_mode_t cur_mode = ctx->stats.active_mode;
    ble_mutex_unlock(&ctx->state_lock);

    int rc = ICCOA_OK;
    if (!shut && cur_mode == ICCOA_BLE_MODE_BT_HUB) {
        rc = ble_hub_send_sync_locked(ctx, true);
    }
    ble_mutex_unlock(&ctx->adv_lock);
    return rc;
}

int iccoa_ble_hci_set_adv_paused(iccoa_ble_hci_t *ctx, bool paused) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.adv_paused = paused;
    ctx->hub_sync_dirty   = true;
    bool inited               = ctx->stats.initialized;
    bool conn                 = ctx->connected;
    bool shut                 = ctx->shutting_down;
    bool dirty                = ctx->adv_dirty;
    bool active               = ctx->stats.adv_enabled;
    iccoa_ble_mode_t cur_mode = ctx->stats.active_mode;
    if (cur_mode == ICCOA_BLE_MODE_BT_HUB) {
        ctx->stats.adv_enabled = (ctx->stats.hub_ready && !paused && !shut);
    }
    ble_mutex_unlock(&ctx->state_lock);

    if (shut) {
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK;
    }
    if (cur_mode == ICCOA_BLE_MODE_BT_HUB) {
        ICCOA_LOGI(TAG, "BT Hub mode: %s ICCOA BLE advertising (sending iccoa_sync paused=%d)",
                   paused ? "pausing" : "resuming", paused ? 1 : 0);
        int hrc = ble_hub_send_sync_locked(ctx, true);
        ble_mutex_unlock(&ctx->adv_lock);
        return hrc;
    }
    if (!inited) {
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK;
    }
    if (conn) {
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK; /* Controller auto-stops ADV on LE connect; 0x05 disconnect obeys adv_paused */
    }
    if (paused) {
        ICCOA_LOGI(TAG, "Pausing ICCOA BLE advertising (LE_Set_Adv_Enable=0)");
        int rc = ble_hci_set_adv_enable_hw(ctx, false);
        ble_mutex_unlock(&ctx->adv_lock);
        return rc;
    }
    if (dirty) {
        if (active) {
            (void)ble_hci_set_adv_enable_hw(ctx, false);
        }
        int prc = ble_hci_program_adv_payloads(ctx);
        if (prc != ICCOA_OK) {
            ble_mutex_unlock(&ctx->adv_lock);
            return prc;
        }
    }
    ble_mutex_lock(&ctx->state_lock);
    bool still_ok = (ctx->stats.initialized && !ctx->stats.adv_paused &&
                     !ctx->connected && !ctx->shutting_down &&
                     !ctx->stats.adv_enabled);
    ble_mutex_unlock(&ctx->state_lock);
    int rc = ICCOA_OK;
    if (still_ok) {
        ICCOA_LOGI(TAG, "Resuming ICCOA BLE advertising (LE_Set_Adv_Enable=1)");
        rc = ble_hci_set_adv_enable_hw(ctx, true);
    }
    ble_mutex_unlock(&ctx->adv_lock);
    return rc;
}

int iccoa_ble_hci_shutdown(iccoa_ble_hci_t *ctx) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    ble_mutex_lock(&ctx->state_lock);
    ctx->shutting_down    = true;
    ctx->stats.adv_paused = true;
    ble_mutex_unlock(&ctx->state_lock);

    iccoa_ble_hci_stop(ctx);

    ble_mutex_lock(&ctx->adv_lock);
    ble_mutex_lock(&ctx->state_lock);
    bool was_hub    = (ctx->stats.active_mode == ICCOA_BLE_MODE_BT_HUB || ctx->hub_sock != BLE_INVALID_SOCK);
    bool conn       = ctx->connected;
    uint16_t handle = ctx->conn_handle;
    bool ready      = (ctx->transport.ops && ctx->transport.ops->send_cmd &&
                       (!ctx->transport.ops->is_ready ||
                        ctx->transport.ops->is_ready(ctx->transport.impl)));
    ble_mutex_unlock(&ctx->state_lock);

    if (was_hub) {
        /* Shared BT Hub mode: send iccoa_unregister over UDP; NEVER reset Hub's USB dongle! */
        ble_hub_exit_locked(ctx, true, false);
        ble_mutex_unlock(&ctx->adv_lock);
        ICCOA_LOGI(TAG, "ICCOA BLE Hub client shutdown complete (iccoa_unregister sent)");
        return ICCOA_OK;
    }

    if (!ready) {
        ble_mutex_lock(&ctx->state_lock);
        ctx->stats.initialized = false;
        ctx->stats.active_mode = ICCOA_BLE_MODE_NONE;
        ble_reset_session_queues_locked(ctx);
        ble_mutex_unlock(&ctx->state_lock);
        ble_mutex_unlock(&ctx->adv_lock);
        return ICCOA_OK;
    }

    int rc = ICCOA_OK;
    uint8_t st = 0;

    /* 1. Disconnect active BLE peer if connected */
    if (conn && handle != 0xFFFFu) {
        uint8_t disc[3];
        iccoa_wr_le16(disc, handle);
        disc[2] = 0x13u; /* Remote User Terminated Connection */
        (void)hci_cmd_sync(ctx, ICCOA_HCI_OP_DISCONNECT, disc, 3u, NULL, NULL, &st);
    }

    /* 2. Immediately stop BLE advertising (LE_Set_Adv_Enable(0)) */
    (void)ble_hci_set_adv_enable_hw(ctx, false);

    /* 3. Hard-reset RTL8761B radio via HCI_Reset (0x0C03) to prevent phantom standby reconnects */
    rc = hci_cmd_sync(ctx, ICCOA_HCI_OP_RESET, NULL, 0u, NULL, NULL, &st);

    ble_mutex_lock(&ctx->state_lock);
    ctx->stats.initialized = false;
    ctx->stats.active_mode = ICCOA_BLE_MODE_NONE;
    ble_reset_session_queues_locked(ctx);
    ble_mutex_unlock(&ctx->state_lock);
    ble_mutex_unlock(&ctx->adv_lock);

    ICCOA_LOGI(TAG, "ICCOA BLE HCI shutdown complete (Adv=0 + HCI_Reset rc=%d)", rc);
    return rc;
}

void iccoa_ble_hci_get_stats(const iccoa_ble_hci_t *ctx, iccoa_ble_hci_stats_t *out) {
    if (!ctx || !out) return;
    iccoa_ble_hci_t *m = (iccoa_ble_hci_t *)ctx;
    ble_mutex_lock(&m->state_lock);
    *out = m->stats;
    ble_mutex_unlock(&m->state_lock);
}

bool iccoa_ble_hci_get_bd_addr(const iccoa_ble_hci_t *ctx,
                               uint8_t out_bd_addr_lsb[6],
                               char out_str[18]) {
    if (!ctx) return false;
    iccoa_ble_hci_t *m = (iccoa_ble_hci_t *)ctx;
    ble_mutex_lock(&m->state_lock);
    bool ok = m->stats.initialized && m->has_bd_addr;
    uint8_t bd[6];
    memcpy(bd, m->stats.bd_addr_lsb, 6u);
    ble_mutex_unlock(&m->state_lock);
    if (out_bd_addr_lsb) {
        memcpy(out_bd_addr_lsb, bd, 6u);
    }
    if (out_str) {
        snprintf(out_str, 18u, "%02x:%02x:%02x:%02x:%02x:%02x",
                 bd[5], bd[4], bd[3], bd[2], bd[1], bd[0]);
    }
    return ok;
}
