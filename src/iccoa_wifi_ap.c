/**
 * @file iccoa_wifi_ap.c
 * @brief VW Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) `bcm0` 5GHz SoftAP
 *        infrastructure manager, RAM incremental PF merger + 30s keepalive,
 *        `auto_bcm2` scan backoff, `castd` stop interlock, and symmetric
 *        CarPlay / HiCar / ICCOA interlock arbitration.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#if defined(__QNX__) || defined(__QNXNTO__) || defined(__APPLE__) || defined(__FreeBSD__)
#include <net/if_dl.h>
#endif
#include <netinet/in.h>
#if defined(__QNX__) || defined(__QNXNTO__)
#include <sys/poll.h>
#else
#include <poll.h>
#endif
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iccoa_wifi_ap.h"

#define TAG "WIFI_AP"

/* ============================================================================
 * 1. Cross-Platform Locks, Socket Init & QNX /tmp Flat-File Helpers
 * ============================================================================ */

#ifdef _WIN32
typedef CRITICAL_SECTION wifi_mutex_t;
static inline void wifi_lock_init(wifi_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void wifi_lock_destroy(wifi_mutex_t *m) { DeleteCriticalSection(m); }
static inline void wifi_lock(wifi_mutex_t *m)         { EnterCriticalSection(m); }
static inline void wifi_unlock(wifi_mutex_t *m)       { LeaveCriticalSection(m); }

static LONG g_wifi_wsa_init = 0;
static void wifi_ensure_wsa(void) {
    if (InterlockedCompareExchange(&g_wifi_wsa_init, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}

static int64_t wifi_get_pid(void) {
    return (int64_t)_getpid();
}
#else
typedef pthread_mutex_t wifi_mutex_t;
static inline void wifi_lock_init(wifi_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void wifi_lock_destroy(wifi_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void wifi_lock(wifi_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void wifi_unlock(wifi_mutex_t *m)       { pthread_mutex_unlock(m); }

static void wifi_ensure_wsa(void) {
}

static int64_t wifi_get_pid(void) {
    return (int64_t)getpid();
}
#endif

static bool wifi_write_flat_file(const char *path, const char *data, size_t len) {
    if (!path || path[0] == '\0' || (!data && len > 0u)) {
        return false;
    }
#ifdef _WIN32
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    size_t wr = (len > 0u) ? fwrite(data, 1u, len, fp) : 0u;
    fflush(fp);
    fclose(fp);
    return (wr == len);
#else
    /* QNX /tmp RAMFS safe: single open with O_TRUNC, zero mkdir, zero rename! */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return false;
    size_t off = 0u;
    bool ok = true;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)n;
    }
    (void)fchmod(fd, 0666);
    close(fd);
    (void)chmod(path, 0666);
    return ok;
#endif
}

static void wifi_remove_flat_file(const char *path) {
    if (!path || path[0] == '\0') return;
#ifdef _WIN32
    (void)remove(path);
#else
    (void)unlink(path);
#endif
}

static size_t wifi_read_file_buf(const char *path, char *dst, size_t cap) {
    if (!path || !dst || cap == 0u) return 0u;
    dst[0] = '\0';
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0u;
    size_t n = fread(dst, 1u, cap - 1u, fp);
    dst[n] = '\0';
    fclose(fp);
    return n;
}

static char *trim_inplace(char *s) {
    if (!s) return s;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0u &&
           (s[len - 1u] == ' ' || s[len - 1u] == '\t' ||
            s[len - 1u] == '\r' || s[len - 1u] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

static bool ascii_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static int append_str(char *dst, size_t cap, size_t *pos, const char *src, size_t len) {
    if (!dst || !pos || !src) return ICCOA_ERR_INVAL;
    if (*pos + len + 1u > cap) return ICCOA_ERR_OVERFLOW;
    if (len > 0u) {
        memcpy(dst + *pos, src, len);
        *pos += len;
    }
    dst[*pos] = '\0';
    return ICCOA_OK;
}

static bool parse_mac_str(const char *str, uint8_t out[6]) {
    if (!str || !out) return false;
    unsigned b[6];
    if (sscanf(str, "%x:%x:%x:%x:%x:%x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
        for (int i = 0; i < 6; i++) {
            if (b[i] > 0xFFu) return false;
            out[i] = (uint8_t)b[i];
        }
        return true;
    }
    return false;
}

/* ============================================================================
 * 2. Channel/Frequency Conversion & ap.config.bcm0 Parser
 * ============================================================================ */

uint32_t iccoa_wifi_channel_to_freq_mhz(int channel) {
    if (channel >= 1 && channel <= 13) {
        return (uint32_t)(2407 + channel * 5);
    }
    if (channel == 14) {
        return 2484u;
    }
    if (channel >= 32 && channel <= 177) {
        return (uint32_t)(5000 + channel * 5);
    }
    return 0u;
}

bool iccoa_wifi_is_5ghz_non_dfs(int channel) {
    switch (channel) {
        case 36: case 40: case 44: case 48:
        case 149: case 153: case 157: case 161: case 165:
            return true;
        default:
            return false;
    }
}

void iccoa_wifi_derive_subnet_24(const char *ip, char out_cidr[32]) {
    if (!out_cidr) return;
    unsigned a = 10u, b = 174u, c = 189u, d = 1u;
    if (ip && sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 &&
        a <= 255u && b <= 255u && c <= 255u && d <= 255u) {
        snprintf(out_cidr, 32u, "%u.%u.%u.0/24", a, b, c);
    } else {
        snprintf(out_cidr, 32u, "%s", ICCOA_WIFI_AP_DEFAULT_SUBNET);
    }
}

int iccoa_wifi_ap_parse_conf_text(const char *text, iccoa_wifi_ap_info_t *out) {
    if (!text || !out) {
        return ICCOA_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    snprintf(out->iface, sizeof(out->iface), "%s", ICCOA_WIFI_AP_DEFAULT_IFACE);
    snprintf(out->ip_addr, sizeof(out->ip_addr), "%s", ICCOA_WIFI_AP_DEFAULT_IP);
    iccoa_wifi_derive_subnet_24(out->ip_addr, out->subnet_cidr);
    out->auth_port = ICCOA_PORT_AUTH;
    out->rtp_port  = ICCOA_PORT_RTP;

    const char *p = text;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        while (llen > 0u && (p[llen - 1u] == '\r' || p[llen - 1u] == '\n')) {
            llen--;
        }

        char line[512];
        if (llen > 0u && llen < sizeof(line)) {
            memcpy(line, p, llen);
            line[llen] = '\0';

            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            if (*s != '\0' && *s != '#') {
                char *eq = strchr(s, '=');
                if (eq) {
                    *eq = '\0';
                    char *key = trim_inplace(s);
                    char *val = eq + 1;

                    if (strcmp(key, "ssid") == 0) {
                        /* Preserve SSID verbatim (spaces inside SSID are legal in 802.11) */
                        snprintf(out->ssid, sizeof(out->ssid), "%s", val);
                    } else if (strcmp(key, "wpa_passphrase") == 0) {
                        /* Preserve WPA2 passphrase verbatim */
                        snprintf(out->psk, sizeof(out->psk), "%s", val);
                    } else if (strcmp(key, "interface") == 0) {
                        char *tv = trim_inplace(val);
                        if (tv[0] != '\0') {
                            snprintf(out->iface, sizeof(out->iface), "%s", tv);
                        }
                    } else if (strcmp(key, "hw_mode") == 0) {
                        char *tv = trim_inplace(val);
                        snprintf(out->hw_mode, sizeof(out->hw_mode), "%s", tv);
                    } else if (strcmp(key, "channel") == 0) {
                        char *tv = trim_inplace(val);
                        out->channel  = atoi(tv);
                        out->freq_mhz = iccoa_wifi_channel_to_freq_mhz(out->channel);
                    } else if (strcmp(key, "ignore_broadcast_ssid") == 0) {
                        char *tv = trim_inplace(val);
                        out->ignore_broadcast_ssid = atoi(tv);
                        out->ssid_hidden = (out->ignore_broadcast_ssid != 0);
                    } else if (strcmp(key, "bssid") == 0) {
                        char *tv = trim_inplace(val);
                        uint8_t mac[6];
                        if (parse_mac_str(tv, mac)) {
                            memcpy(out->bssid_bytes, mac, 6u);
                            snprintf(out->bssid, sizeof(out->bssid),
                                     "%02x:%02x:%02x:%02x:%02x:%02x",
                                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
                            out->has_bssid = true;
                        }
                    }
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
    }

    if (out->ssid_hidden) {
        ICCOA_LOGW(TAG, "SoftAP %s has ignore_broadcast_ssid=%d (hidden SSID)! "
                        "Samsung S26U WifiNetworkSpecifier omits setIsHiddenSsid(true); "
                        "enable hotspot visibility in MIB3 WLAN settings!",
                   out->iface, out->ignore_broadcast_ssid);
    }

    if (out->channel > 0 && out->freq_mhz >= 5000u && !iccoa_wifi_is_5ghz_non_dfs(out->channel)) {
        ICCOA_LOGW(TAG, "SoftAP %s channel=%d (%u MHz) is DFS/non-standard; non-DFS UNII-1/3 preferred",
                   out->iface, out->channel, (unsigned)out->freq_mhz);
    }

    /* 就绪判定：SSID 非空且密码 >= 6 位（途锐 MIB3 出厂默认 123456 为 6 位，低于 WPA2 常规 8 位下限） */
    out->valid = (out->ssid[0] != '\0' && strlen(out->psk) >= 6u);
    return out->valid ? ICCOA_OK : ICCOA_ERR_PROTO;
}

int iccoa_wifi_ap_read_conf_file(const char *conf_path, iccoa_wifi_ap_info_t *out) {
    if (!conf_path || conf_path[0] == '\0' || !out) {
        return ICCOA_ERR_INVAL;
    }
    char buf[8192];
    size_t n = wifi_read_file_buf(conf_path, buf, sizeof(buf));
    if (n == 0u) {
        memset(out, 0, sizeof(*out));
        snprintf(out->iface, sizeof(out->iface), "%s", ICCOA_WIFI_AP_DEFAULT_IFACE);
        snprintf(out->ip_addr, sizeof(out->ip_addr), "%s", ICCOA_WIFI_AP_DEFAULT_IP);
        iccoa_wifi_derive_subnet_24(out->ip_addr, out->subnet_cidr);
        out->auth_port = ICCOA_PORT_AUTH;
        out->rtp_port  = ICCOA_PORT_RTP;
        return ICCOA_ERR_NOT_FOUND;
    }
    int rc = iccoa_wifi_ap_parse_conf_text(buf, out);
    snprintf(out->conf_path, sizeof(out->conf_path), "%s", conf_path);
    return rc;
}

int iccoa_wifi_ap_query_iface_addr(const char *iface,
                                   char *out_ip, size_t ip_cap,
                                   char *out_bssid, size_t bssid_cap,
                                   uint8_t out_mac[6]) {
    if (out_ip && ip_cap > 0u) {
        snprintf(out_ip, ip_cap, "%s", ICCOA_WIFI_AP_DEFAULT_IP);
    }
    if (out_bssid && bssid_cap > 0u) {
        out_bssid[0] = '\0';
    }
    if (out_mac) {
        memset(out_mac, 0, 6u);
    }
    if (!iface || iface[0] == '\0') {
        return ICCOA_ERR_INVAL;
    }

#ifdef _WIN32
    (void)iface;
    return ICCOA_ERR_NOT_FOUND;
#else
    struct ifaddrs *iflist = NULL;
    if (getifaddrs(&iflist) != 0 || !iflist) {
        return ICCOA_ERR_IO;
    }

    bool got_ip  = false;
    bool got_mac = false;

    for (struct ifaddrs *ifa = iflist; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr) continue;
        if (strcmp(ifa->ifa_name, iface) != 0) continue;

        if (ifa->ifa_addr->sa_family == AF_INET && !got_ip) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
            char ip_tmp[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &sin->sin_addr, ip_tmp, sizeof(ip_tmp)) != NULL) {
                if (out_ip && ip_cap > 0u) {
                    snprintf(out_ip, ip_cap, "%s", ip_tmp);
                }
                got_ip = true;
            }
        }
#ifdef AF_LINK
        else if (ifa->ifa_addr->sa_family == AF_LINK && !got_mac) {
            const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)ifa->ifa_addr;
            if (sdl->sdl_alen == 6) {
                const uint8_t *ll = (const uint8_t *)CLLADDR(sdl);
                if (out_mac) {
                    memcpy(out_mac, ll, 6u);
                }
                if (out_bssid && bssid_cap > 0u) {
                    snprintf(out_bssid, bssid_cap, "%02x:%02x:%02x:%02x:%02x:%02x",
                             ll[0], ll[1], ll[2], ll[3], ll[4], ll[5]);
                }
                got_mac = true;
            }
        }
#endif
    }

    freeifaddrs(iflist);
    return (got_ip || got_mac) ? ICCOA_OK : ICCOA_ERR_NOT_FOUND;
#endif
}

/* ============================================================================
 * 3. P2878 PF RAM Incremental Merger (Pure Host-Testable Functions)
 * ============================================================================ */

static bool pf_line_is_macro_def(const char *tr) {
    if (!tr || !(isalpha((unsigned char)tr[0]) || tr[0] == '_')) {
        return false;
    }
    size_t i = 1u;
    while (tr[i] && (isalnum((unsigned char)tr[i]) || tr[i] == '_')) {
        i++;
    }
    while (tr[i] == ' ' || tr[i] == '\t') {
        i++;
    }
    return (tr[i] == '=');
}

static bool pf_line_starts_kw(const char *tr, const char *kw) {
    size_t klen = strlen(kw);
    if (!tr || strncmp(tr, kw, klen) != 0) {
        return false;
    }
    return (tr[klen] == ' ' || tr[klen] == '\t');
}

static bool pf_line_has_on_iface(const char *tr, const char *iface) {
    if (!tr || !iface || iface[0] == '\0') return false;
    size_t ilen = strlen(iface);
    const char *p = tr;
    while ((p = strstr(p, "on ")) != NULL) {
        bool left_ok = (p == tr) || isspace((unsigned char)p[-1]);
        if (left_ok) {
            const char *q = p + 3;
            while (*q == ' ' || *q == '\t') q++;
            if (strncmp(q, iface, ilen) == 0 &&
                (q[ilen] == '\0' || isspace((unsigned char)q[ilen]))) {
                return true;
            }
        }
        p += 3;
    }
    return false;
}

static bool pf_line_has_port_num(const char *tr, uint16_t port) {
    if (!tr || port == 0u) return false;
    char num[16];
    snprintf(num, sizeof(num), "%u", (unsigned)port);
    size_t nlen = strlen(num);

    const char *p = strstr(tr, "port");
    while (p != NULL) {
        bool left_ok = (p == tr) || isspace((unsigned char)p[-1]);
        if (left_ok && (p[4] == ' ' || p[4] == '\t')) {
            const char *q = p + 4;
            while (*q != '\0') {
                const char *hit = strstr(q, num);
                if (!hit) break;
                bool b_left  = (hit == tr) || !isdigit((unsigned char)hit[-1]);
                bool b_right = !isdigit((unsigned char)hit[nlen]);
                if (b_left && b_right) {
                    return true;
                }
                q = hit + 1;
            }
        }
        p = strstr(p + 4, "port");
    }
    return false;
}

static bool pf_line_matches_proto(const char *tr, const char *proto) {
    if (!tr || !proto) return false;
    const char *p = strstr(tr, "proto");
    if (!p) return false;
    size_t plen = strlen(proto);
    p += 5;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, proto, plen) == 0 &&
        (p[plen] == '\0' || isspace((unsigned char)p[plen]))) {
        return true;
    }
    if (*p == '{') {
        const char *rb = strchr(p, '}');
        if (!rb) return false;
        const char *q = p + 1;
        while (q < rb) {
            const char *hit = strstr(q, proto);
            if (!hit || hit >= rb) break;
            bool left_ok  = !isalpha((unsigned char)hit[-1]);
            bool right_ok = !isalpha((unsigned char)hit[plen]);
            if (left_ok && right_ok) {
                return true;
            }
            q = hit + 1;
        }
    }
    return false;
}

int iccoa_wifi_pf_strip_queue_clause(const char *line, char *out_buf, size_t out_cap) {
    if (!line || !out_buf || out_cap == 0u) {
        return ICCOA_ERR_INVAL;
    }
    size_t len = strlen(line);
    size_t pos = 0u;
    bool in_quote = false;
    size_t i = 0u;

    while (i < len) {
        char c = line[i];
        if (c == '"') {
            in_quote = !in_quote;
            if (pos + 1u >= out_cap) return ICCOA_ERR_OVERFLOW;
            out_buf[pos++] = c;
            i++;
            continue;
        }
        if (!in_quote &&
            i > 0u && isspace((unsigned char)line[i - 1u]) &&
            i + 5u <= len && strncmp(line + i, "queue", 5u) == 0 &&
            (i + 5u == len || line[i + 5u] == '(' || isspace((unsigned char)line[i + 5u]))) {
            size_t j = i + 5u;
            while (j < len && (line[j] == ' ' || line[j] == '\t')) {
                j++;
            }
            if (j < len && line[j] == '(') {
                j++;
                while (j < len && line[j] != ')') {
                    j++;
                }
                if (j < len && line[j] == ')') {
                    j++;
                }
                while (pos > 0u && (out_buf[pos - 1u] == ' ' || out_buf[pos - 1u] == '\t')) {
                    pos--;
                }
                if (j < len && !isspace((unsigned char)line[j]) && pos > 0u) {
                    if (pos + 1u >= out_cap) return ICCOA_ERR_OVERFLOW;
                    out_buf[pos++] = ' ';
                }
                i = j;
                continue;
            } else if (j < len && (isalnum((unsigned char)line[j]) || line[j] == '_' || line[j] == '-')) {
                while (j < len && (isalnum((unsigned char)line[j]) || line[j] == '_' || line[j] == '-')) {
                    j++;
                }
                while (pos > 0u && (out_buf[pos - 1u] == ' ' || out_buf[pos - 1u] == '\t')) {
                    pos--;
                }
                if (j < len && !isspace((unsigned char)line[j]) && pos > 0u) {
                    if (pos + 1u >= out_cap) return ICCOA_ERR_OVERFLOW;
                    out_buf[pos++] = ' ';
                }
                i = j;
                continue;
            }
        }
        if (pos + 1u >= out_cap) return ICCOA_ERR_OVERFLOW;
        out_buf[pos++] = c;
        i++;
    }

    while (pos > 0u && (out_buf[pos - 1u] == ' ' || out_buf[pos - 1u] == '\t')) {
        pos--;
    }
    out_buf[pos] = '\0';
    return ICCOA_OK;
}

bool iccoa_wifi_pf_has_effective_rules(const char *live_r) {
    if (!live_r) {
        return false;
    }
    const char *p = live_r;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;
        size_t i = 0u;
        while (i < llen && (p[i] == ' ' || p[i] == '\t')) {
            i++;
        }
        if (i < llen && p[i] != '#') {
            return true;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

bool iccoa_wifi_pf_has_iccoa_rules(const char *live_r,
                                   const char *iface,
                                   uint16_t auth_port,
                                   uint16_t rtp_port) {
    if (!live_r || !iface || iface[0] == '\0') {
        return false;
    }
    if (auth_port == 0u) auth_port = ICCOA_PORT_AUTH;
    if (rtp_port == 0u)  rtp_port  = ICCOA_PORT_RTP;

    bool has_auth_tcp = false;
    bool has_rtp_tcp  = false;
    bool has_rtp_udp  = false;

    const char *p = live_r;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;

        char copy[512];
        if (llen > 0u && llen < sizeof(copy)) {
            memcpy(copy, p, llen);
            copy[llen] = '\0';
            char *tr = trim_inplace(copy);
            if (pf_line_starts_kw(tr, "pass") &&
                strstr(tr, " in ") != NULL &&
                pf_line_has_on_iface(tr, iface)) {
                if (pf_line_matches_proto(tr, "tcp") && pf_line_has_port_num(tr, auth_port)) {
                    has_auth_tcp = true;
                }
                if (pf_line_matches_proto(tr, "tcp") && pf_line_has_port_num(tr, rtp_port)) {
                    has_rtp_tcp = true;
                }
                if (pf_line_matches_proto(tr, "udp") && pf_line_has_port_num(tr, rtp_port)) {
                    has_rtp_udp = true;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return has_auth_tcp && has_rtp_tcp && has_rtp_udp;
}

typedef enum pf_etc_section {
    PF_ETC_MACROS = 0,
    PF_ETC_TABLES,
    PF_ETC_OPTIONS,
    PF_ETC_QUEUES
} pf_etc_section_t;

static int append_etc_pf_section(const char *etc_pf_conf, pf_etc_section_t sec,
                                 bool *io_saw_skip_lo0,
                                 char *out_buf, size_t out_cap, size_t *out_pos) {
    if (!etc_pf_conf) return ICCOA_OK;
    const char *p = etc_pf_conf;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;

        char copy[512];
        if (llen > 0u && llen < sizeof(copy)) {
            memcpy(copy, p, llen);
            copy[llen] = '\0';
            char *tr = trim_inplace(copy);
            if (tr[0] != '\0' && tr[0] != '#') {
                bool take = false;
                switch (sec) {
                    case PF_ETC_MACROS:
                        take = pf_line_is_macro_def(tr);
                        break;
                    case PF_ETC_TABLES:
                        take = pf_line_starts_kw(tr, "table");
                        break;
                    case PF_ETC_OPTIONS:
                        take = pf_line_starts_kw(tr, "set");
                        if (take && io_saw_skip_lo0 && strstr(tr, "skip") && strstr(tr, "lo0")) {
                            *io_saw_skip_lo0 = true;
                        }
                        break;
                    case PF_ETC_QUEUES:
                        take = pf_line_starts_kw(tr, "altq") || pf_line_starts_kw(tr, "queue");
                        break;
                }
                if (take) {
                    int rc = append_str(out_buf, out_cap, out_pos, tr, strlen(tr));
                    if (rc != ICCOA_OK) return rc;
                    rc = append_str(out_buf, out_cap, out_pos, "\n", 1u);
                    if (rc != ICCOA_OK) return rc;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return ICCOA_OK;
}

static bool pf_line_is_our_iccoa_rule(const char *tr, const char *iface,
                                      uint16_t auth_port, uint16_t rtp_port) {
    if (!pf_line_starts_kw(tr, "pass") || strstr(tr, " in ") == NULL) {
        return false;
    }
    if (!pf_line_has_on_iface(tr, iface)) {
        return false;
    }
    if (pf_line_has_port_num(tr, auth_port) || pf_line_has_port_num(tr, rtp_port)) {
        return true;
    }
    return false;
}

static bool pf_line_has_token(const char *tr, const char *tok) {
    if (!tr || !tok || tok[0] == '\0') return false;
    size_t tlen = strlen(tok);
    const char *p = tr;
    while ((p = strstr(p, tok)) != NULL) {
        bool left_ok  = (p == tr) || isspace((unsigned char)p[-1]);
        bool right_ok = (p[tlen] == '\0') || isspace((unsigned char)p[tlen]);
        if (left_ok && right_ok) {
            return true;
        }
        p += tlen;
    }
    return false;
}

static bool pf_line_is_iface_catchall_block(const char *tr, const char *iface) {
    if (!pf_line_starts_kw(tr, "block")) {
        return false;
    }
    /* Match catch-all `block [drop|return] [in] [quick] on <iface> ... from any to (<iface>...)`
     * or `block [drop|return] [in] [quick] on <iface> ... all [queue(...)|label ...]` */
    if (pf_line_has_on_iface(tr, iface)) {
        char to_iface[48];
        snprintf(to_iface, sizeof(to_iface), "to (%s", iface);
        if (strstr(tr, "from any") != NULL && strstr(tr, to_iface) != NULL) {
            return true;
        }
        if (pf_line_has_token(tr, "all") && !pf_line_has_token(tr, "out")) {
            return true;
        }
        return false;
    }
    /* Match global catch-all block rules (not scoped to another interface):
     * e.g. `block all`, `block drop all`, `block drop in all`, `block return all`,
     * `block return in all`, with or without trailing `queue(...)` / `label ...` */
    if (!pf_line_has_token(tr, "on") &&
        pf_line_has_token(tr, "all") &&
        !pf_line_has_token(tr, "out")) {
        return true;
    }
    return false;
}

static int emit_iccoa_pf_rules(char *out_buf, size_t out_cap, size_t *pos,
                               const char *rule_auth, size_t n_auth,
                               const char *rule_rtp, size_t n_rtp) {
    int rc = append_str(out_buf, out_cap, pos, rule_auth, n_auth);
    if (rc != ICCOA_OK) return rc;
    rc = append_str(out_buf, out_cap, pos, "\n", 1u);
    if (rc != ICCOA_OK) return rc;
    rc = append_str(out_buf, out_cap, pos, rule_rtp, n_rtp);
    if (rc != ICCOA_OK) return rc;
    return append_str(out_buf, out_cap, pos, "\n", 1u);
}

int iccoa_wifi_pf_build_merged_conf(const char *etc_pf_conf,
                                    const char *live_r,
                                    const char *live_n,
                                    const char *iface,
                                    const char *subnet_cidr,
                                    uint16_t auth_port,
                                    uint16_t rtp_port,
                                    bool strip_queues,
                                    char *out_buf,
                                    size_t out_cap) {
    if (!iface || iface[0] == '\0' || !subnet_cidr || subnet_cidr[0] == '\0' ||
        !out_buf || out_cap < 256u) {
        return ICCOA_ERR_INVAL;
    }
    if (auth_port == 0u) auth_port = ICCOA_PORT_AUTH;
    if (rtp_port == 0u)  rtp_port  = ICCOA_PORT_RTP;

    char rule_auth[256];
    char rule_rtp[256];
    /* Strict QNX 6.6 / OpenBSD 4.x PF syntax (aligned with P2878 /etc/pf.conf L160/L180/L183):
     * explicit `inet` prevents IPv4 CIDR vs dual-stack `(bcm0)` AF error, and
     * `source-track rule` is mandatory before `max-src-nodes` / `max-src-states`. */
    int n_auth = snprintf(rule_auth, sizeof(rule_auth),
                          "pass in quick on %s inet proto tcp from %s to (%s) port %u keep state (max 128, source-track rule, max-src-nodes 8, max-src-states %u)",
                          iface, subnet_cidr, iface, (unsigned)auth_port,
                          (unsigned)ICCOA_WIFI_PF_MAX_SRC_STATES);
    int n_rtp  = snprintf(rule_rtp, sizeof(rule_rtp),
                          "pass in quick on %s inet proto {tcp, udp} from %s to (%s) port %u keep state (max 128, source-track rule, max-src-nodes 8, max-src-states %u)",
                          iface, subnet_cidr, iface, (unsigned)rtp_port,
                          (unsigned)ICCOA_WIFI_PF_MAX_SRC_STATES);
    if (n_auth <= 0 || (size_t)n_auth >= sizeof(rule_auth) ||
        n_rtp <= 0  || (size_t)n_rtp  >= sizeof(rule_rtp)) {
        return ICCOA_ERR_OVERFLOW;
    }

    size_t pos = 0u;
    out_buf[0] = '\0';
    bool saw_skip_lo0 = false;
    int rc;

    /* Strict OpenBSD/QNX PF section order:
     * 1. Macros -> 2. Tables -> 3. Options -> 4. Scrub -> 5. ALTQ/Queue -> 6. NAT/RDR -> 7. Filter */
    if (!strip_queues) {
        rc = append_etc_pf_section(etc_pf_conf, PF_ETC_MACROS, NULL, out_buf, out_cap, &pos);
        if (rc != ICCOA_OK) return rc;
    }
    rc = append_etc_pf_section(etc_pf_conf, PF_ETC_TABLES, NULL, out_buf, out_cap, &pos);
    if (rc != ICCOA_OK) return rc;
    rc = append_etc_pf_section(etc_pf_conf, PF_ETC_OPTIONS, &saw_skip_lo0, out_buf, out_cap, &pos);
    if (rc != ICCOA_OK) return rc;
    if (!saw_skip_lo0) {
        static const char k_lo0[] = "set skip on lo0\n";
        rc = append_str(out_buf, out_cap, &pos, k_lo0, sizeof(k_lo0) - 1u);
        if (rc != ICCOA_OK) return rc;
    }

    /* 4. Scrub lines from live_r */
    if (live_r) {
        const char *p = live_r;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            if (llen > 0u && p[llen - 1u] == '\r') llen--;
            char copy[512];
            if (llen > 0u && llen < sizeof(copy)) {
                memcpy(copy, p, llen);
                copy[llen] = '\0';
                char *tr = trim_inplace(copy);
                if (pf_line_starts_kw(tr, "scrub")) {
                    rc = append_str(out_buf, out_cap, &pos, tr, strlen(tr));
                    if (rc != ICCOA_OK) return rc;
                    rc = append_str(out_buf, out_cap, &pos, "\n", 1u);
                    if (rc != ICCOA_OK) return rc;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }

    /* 5. Queueing definitions from /etc/pf.conf ONLY when !strip_queues (NEVER pfctl -sq!) */
    if (!strip_queues) {
        rc = append_etc_pf_section(etc_pf_conf, PF_ETC_QUEUES, NULL, out_buf, out_cap, &pos);
        if (rc != ICCOA_OK) return rc;
    }

    /* 6. Translation (NAT/RDR) from live_n */
    if (live_n) {
        const char *p = live_n;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            if (llen > 0u && p[llen - 1u] == '\r') llen--;
            char copy[512];
            if (llen > 0u && llen < sizeof(copy)) {
                memcpy(copy, p, llen);
                copy[llen] = '\0';
                char *tr = trim_inplace(copy);
                if (tr[0] != '\0' && tr[0] != '#') {
                    rc = append_str(out_buf, out_cap, &pos, tr, strlen(tr));
                    if (rc != ICCOA_OK) return rc;
                    rc = append_str(out_buf, out_cap, &pos, "\n", 1u);
                    if (rc != ICCOA_OK) return rc;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }

    /* 7. Filter rules: preserve ALL live rules (bcm2 {2012,8080}, 50421, ncm0, carplay0...),
     *    deduplicate any stale copy of our 57209/15550 rules, and inject our two rules
     *    strictly BEFORE the catch-all `block ... on <iface>` / `block all`. */
    bool inserted = false;
    if (live_r) {
        const char *p = live_r;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            if (llen > 0u && p[llen - 1u] == '\r') llen--;

            char copy[512];
            char stripped[512];
            if (llen > 0u && llen < sizeof(copy)) {
                memcpy(copy, p, llen);
                copy[llen] = '\0';
                char *tr = trim_inplace(copy);
                if (tr[0] != '\0' && tr[0] != '#' && !pf_line_starts_kw(tr, "scrub")) {
                    if (pf_line_is_our_iccoa_rule(tr, iface, auth_port, rtp_port)) {
                        /* Skip old copy so output stays 100% idempotent */
                    } else {
                        if (!inserted && pf_line_is_iface_catchall_block(tr, iface)) {
                            rc = emit_iccoa_pf_rules(out_buf, out_cap, &pos,
                                                     rule_auth, (size_t)n_auth,
                                                     rule_rtp, (size_t)n_rtp);
                            if (rc != ICCOA_OK) return rc;
                            inserted = true;
                        }
                        const char *emit = tr;
                        if (strip_queues) {
                            if (iccoa_wifi_pf_strip_queue_clause(tr, stripped, sizeof(stripped)) == ICCOA_OK) {
                                emit = stripped;
                            }
                        }
                        if (emit[0] != '\0') {
                            rc = append_str(out_buf, out_cap, &pos, emit, strlen(emit));
                            if (rc != ICCOA_OK) return rc;
                            rc = append_str(out_buf, out_cap, &pos, "\n", 1u);
                            if (rc != ICCOA_OK) return rc;
                        }
                    }
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }

    if (!inserted) {
        rc = emit_iccoa_pf_rules(out_buf, out_cap, &pos,
                                 rule_auth, (size_t)n_auth,
                                 rule_rtp, (size_t)n_rtp);
        if (rc != ICCOA_OK) return rc;
    }

    return ICCOA_OK;
}

/* ============================================================================
 * 4. Stateful Manager Definition & QNX Production PF Backend
 * ============================================================================ */

struct iccoa_wifi_ap {
    char     iface[32];
    char     ap_conf_path[256];
    char     ap_conf_fallback_path[256];
    char     default_ip[32];
    char     etc_pf_path[256];
    char     pf_tmp_path[256];
    char     pf_err_path[256];
    char     pf_fail_path[256];
    char     startup_flag_path[256];
    char     wpa_bcm2_ctrl_path[256];
    char     castd_host[64];
    uint16_t castd_port;
    uint16_t auth_port;
    uint16_t rtp_port;
    uint32_t pf_keepalive_ms;
    uint32_t pf_boot_defer_ms;
    uint32_t pf_altq_retry_ms;

    char     hicar_active_path[256];
    char     carplay_active_path[256];
    char     cl_status_path[256];
    char     bridge_state_path[256];
    char     proj_owner_path[256];
    int      active_stale_sec;
    int      bridge_stale_sec;

    bool                  has_custom_pf_ops;
    iccoa_wifi_pf_ops_t   pf_ops;
    iccoa_wifi_wpa_cmd_fn wpa_cmd_fn;
    void                 *wpa_cmd_user;

    wifi_mutex_t          lock;
    iccoa_wifi_ap_info_t  info;
    bool                  info_loaded_once;
    iccoa_wifi_ap_stats_t stats;
    uint64_t              boot_t0_ms;
    bool                  has_boot_t0;
    bool                  pf_boot_deferred;
    bool                  pf_altq_deferred;
    uint64_t              pf_altq_retry_at_ms;
    uint32_t              altq_busy_retries;
    uint64_t              last_pf_check_ms;
    bool                  has_pf_check;
    bool                  carplay_hint;
    bool                  usb_apple_present;
    bool                  bcm2_scan_backed_off;
    uint32_t              wpa_seq;
};

#if defined(__QNX__) || defined(__QNXNTO__)

static const char *qnx_pfctl_bin(void) {
    if (access("/mnt/app/armle/sbin/pfctl", X_OK) == 0) {
        return "/mnt/app/armle/sbin/pfctl";
    }
    return "pfctl";
}

static int qnx_run_shell_cmd(const char *cmd) {
    int rc = system(cmd);
    if (rc == -1) {
        return ICCOA_ERR_IO;
    }
    if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0) {
        return ICCOA_OK;
    }
    return ICCOA_ERR_IO;
}

static int qnx_pf_read_cmd(const char *flag, char *out_buf, size_t cap) {
    if (!out_buf || cap == 0u) return ICCOA_ERR_INVAL;
    out_buf[0] = '\0';
    wifi_remove_flat_file(ICCOA_WIFI_PF_LIVE_TMP_PATH);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "%s %s >%s 2>/dev/null",
             qnx_pfctl_bin(), flag, ICCOA_WIFI_PF_LIVE_TMP_PATH);
    /* QNX 6.6 P2878 libc.so.3 exports system() (not popen/pclose): strictly verify
     * shell exit status (WIFEXITED && WEXITSTATUS == 0) before trusting output! */
    int st = system(cmd);
    if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        wifi_remove_flat_file(ICCOA_WIFI_PF_LIVE_TMP_PATH);
        out_buf[0] = '\0';
        return ICCOA_ERR_IO;
    }
    (void)wifi_read_file_buf(ICCOA_WIFI_PF_LIVE_TMP_PATH, out_buf, cap);
    wifi_remove_flat_file(ICCOA_WIFI_PF_LIVE_TMP_PATH);
    return ICCOA_OK;
}

static int qnx_pf_read_live_rules(void *user, char *out_buf, size_t cap) {
    (void)user;
    return qnx_pf_read_cmd("-sr", out_buf, cap);
}

static int qnx_pf_read_live_nat(void *user, char *out_buf, size_t cap) {
    (void)user;
    return qnx_pf_read_cmd("-sn", out_buf, cap);
}

static int qnx_pf_read_etc(void *user, char *out_buf, size_t cap) {
    const iccoa_wifi_ap_t *ap = (const iccoa_wifi_ap_t *)user;
    const char *path = (ap && ap->etc_pf_path[0]) ? ap->etc_pf_path : ICCOA_WIFI_AP_DEFAULT_ETC_PF;
    (void)wifi_read_file_buf(path, out_buf, cap);
    return ICCOA_OK;
}

static int qnx_pf_dry_run_file(void *user, const char *conf_path, const char *err_path) {
    (void)user;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "%s -nf %s >/dev/null 2>%s",
             qnx_pfctl_bin(), conf_path, err_path);
    return qnx_run_shell_cmd(cmd);
}

static int qnx_pf_apply_file(void *user, const char *conf_path, const char *err_path) {
    (void)user;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "%s -f %s >/dev/null 2>%s",
             qnx_pfctl_bin(), conf_path, err_path);
    return qnx_run_shell_cmd(cmd);
}

#endif /* __QNX__ || __QNXNTO__ */

void iccoa_wifi_ap_config_init(iccoa_wifi_ap_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->iface                 = ICCOA_WIFI_AP_DEFAULT_IFACE;
    cfg->ap_conf_path          = ICCOA_WIFI_AP_DEFAULT_CONF_PATH;
    cfg->ap_conf_fallback_path = NULL; /* Auto -> /tmp/ap.config.bcm1 when ap_conf_path is default */
    cfg->default_ip            = ICCOA_WIFI_AP_DEFAULT_IP;
    cfg->etc_pf_path           = ICCOA_WIFI_AP_DEFAULT_ETC_PF;
    cfg->pf_tmp_path           = ICCOA_WIFI_PF_TMP_PATH;
    cfg->pf_err_path           = ICCOA_WIFI_PF_ERR_PATH;
    cfg->pf_fail_path          = ICCOA_WIFI_PF_FAIL_PATH;
#if defined(__QNX__) || defined(__QNXNTO__)
    cfg->startup_flag_path     = ICCOA_WIFI_STARTUP_FLAG_PATH;
    cfg->pf_boot_defer_ms      = ICCOA_WIFI_PF_BOOT_DEFER_MS;
#else
    cfg->startup_flag_path     = NULL;
    cfg->pf_boot_defer_ms      = 0u;
#endif
    cfg->pf_altq_retry_ms      = ICCOA_WIFI_PF_ALTQ_RETRY_MS;
    cfg->wpa_bcm2_ctrl_path    = ICCOA_WIFI_WPA_BCM2_CTRL_PATH;
    cfg->castd_host            = ICCOA_WIFI_CASTD_HOST;
    cfg->castd_port            = ICCOA_WIFI_CASTD_PORT;
    cfg->auth_port             = ICCOA_PORT_AUTH;
    cfg->rtp_port              = ICCOA_PORT_RTP;
    cfg->pf_keepalive_ms       = ICCOA_WIFI_PF_KEEPALIVE_MS;
    cfg->hicar_active_path     = ICCOA_WIFI_HICAR_ACTIVE_PATH;
    cfg->carplay_active_path   = ICCOA_WIFI_CARPLAY_ACTIVE_PATH;
    cfg->cl_status_path        = ICCOA_WIFI_CL_STATUS_PATH;
    cfg->bridge_state_path     = ICCOA_WIFI_BRIDGE_STATE_PATH;
    cfg->proj_owner_path       = ICCOA_WIFI_PROJ_OWNER_PATH;
    cfg->active_stale_sec      = ICCOA_WIFI_ACTIVE_STALE_SEC;
    cfg->bridge_stale_sec      = ICCOA_WIFI_BRIDGE_STALE_SEC;
}

iccoa_wifi_ap_t *iccoa_wifi_ap_create(const iccoa_wifi_ap_config_t *cfg) {
    wifi_ensure_wsa();

    iccoa_wifi_ap_t *ap = (iccoa_wifi_ap_t *)calloc(1u, sizeof(*ap));
    if (!ap) return NULL;

    iccoa_wifi_ap_config_t def;
    iccoa_wifi_ap_config_init(&def);
    const iccoa_wifi_ap_config_t *c = cfg ? cfg : &def;

    snprintf(ap->iface, sizeof(ap->iface), "%s",
             (c->iface && c->iface[0]) ? c->iface : def.iface);
    snprintf(ap->ap_conf_path, sizeof(ap->ap_conf_path), "%s",
             (c->ap_conf_path && c->ap_conf_path[0]) ? c->ap_conf_path : def.ap_conf_path);
    if (c->ap_conf_fallback_path != NULL) {
        snprintf(ap->ap_conf_fallback_path, sizeof(ap->ap_conf_fallback_path), "%s",
                 c->ap_conf_fallback_path);
    } else if (strcmp(ap->ap_conf_path, ICCOA_WIFI_AP_DEFAULT_CONF_PATH) == 0) {
        /* Real VW Touareg P2878 runs hostapd-2.5-wapi on /tmp/ap.config.bcm1 (interface=bcm0)! */
        snprintf(ap->ap_conf_fallback_path, sizeof(ap->ap_conf_fallback_path), "%s",
                 ICCOA_WIFI_AP_FALLBACK_CONF_PATH);
    } else {
        ap->ap_conf_fallback_path[0] = '\0';
    }
    snprintf(ap->default_ip, sizeof(ap->default_ip), "%s",
             (c->default_ip && c->default_ip[0]) ? c->default_ip : def.default_ip);
    snprintf(ap->etc_pf_path, sizeof(ap->etc_pf_path), "%s",
             (c->etc_pf_path && c->etc_pf_path[0]) ? c->etc_pf_path : def.etc_pf_path);
    snprintf(ap->pf_tmp_path, sizeof(ap->pf_tmp_path), "%s",
             (c->pf_tmp_path && c->pf_tmp_path[0]) ? c->pf_tmp_path : def.pf_tmp_path);
    snprintf(ap->pf_err_path, sizeof(ap->pf_err_path), "%s",
             (c->pf_err_path && c->pf_err_path[0]) ? c->pf_err_path : def.pf_err_path);
    snprintf(ap->pf_fail_path, sizeof(ap->pf_fail_path), "%s",
             (c->pf_fail_path && c->pf_fail_path[0]) ? c->pf_fail_path : def.pf_fail_path);
    if (c->startup_flag_path && c->startup_flag_path[0]) {
        snprintf(ap->startup_flag_path, sizeof(ap->startup_flag_path), "%s", c->startup_flag_path);
    } else {
        ap->startup_flag_path[0] = '\0';
    }
    snprintf(ap->wpa_bcm2_ctrl_path, sizeof(ap->wpa_bcm2_ctrl_path), "%s",
             (c->wpa_bcm2_ctrl_path && c->wpa_bcm2_ctrl_path[0]) ? c->wpa_bcm2_ctrl_path : def.wpa_bcm2_ctrl_path);
    snprintf(ap->castd_host, sizeof(ap->castd_host), "%s",
             (c->castd_host && c->castd_host[0]) ? c->castd_host : def.castd_host);

    ap->castd_port       = c->castd_port ? c->castd_port : def.castd_port;
    ap->auth_port        = c->auth_port ? c->auth_port : def.auth_port;
    ap->rtp_port         = c->rtp_port ? c->rtp_port : def.rtp_port;
    ap->pf_keepalive_ms  = c->pf_keepalive_ms ? c->pf_keepalive_ms : def.pf_keepalive_ms;
    ap->pf_boot_defer_ms = c->pf_boot_defer_ms;
    ap->pf_altq_retry_ms = c->pf_altq_retry_ms ? c->pf_altq_retry_ms : def.pf_altq_retry_ms;

    snprintf(ap->hicar_active_path, sizeof(ap->hicar_active_path), "%s",
             (c->hicar_active_path && c->hicar_active_path[0]) ? c->hicar_active_path : def.hicar_active_path);
    snprintf(ap->carplay_active_path, sizeof(ap->carplay_active_path), "%s",
             (c->carplay_active_path && c->carplay_active_path[0]) ? c->carplay_active_path : def.carplay_active_path);
    snprintf(ap->cl_status_path, sizeof(ap->cl_status_path), "%s",
             (c->cl_status_path && c->cl_status_path[0]) ? c->cl_status_path : def.cl_status_path);
    snprintf(ap->bridge_state_path, sizeof(ap->bridge_state_path), "%s",
             (c->bridge_state_path && c->bridge_state_path[0]) ? c->bridge_state_path : def.bridge_state_path);
    snprintf(ap->proj_owner_path, sizeof(ap->proj_owner_path), "%s",
             (c->proj_owner_path && c->proj_owner_path[0]) ? c->proj_owner_path : def.proj_owner_path);

    ap->active_stale_sec = (c->active_stale_sec > 0) ? c->active_stale_sec : def.active_stale_sec;
    ap->bridge_stale_sec = (c->bridge_stale_sec > 0) ? c->bridge_stale_sec : def.bridge_stale_sec;

    if (c->pf_ops) {
        ap->has_custom_pf_ops = true;
        ap->pf_ops            = *c->pf_ops;
    }
#if defined(__QNX__) || defined(__QNXNTO__)
    else {
        ap->has_custom_pf_ops        = true;
        ap->pf_ops.read_live_rules   = qnx_pf_read_live_rules;
        ap->pf_ops.read_live_nat     = qnx_pf_read_live_nat;
        ap->pf_ops.read_etc_pf       = qnx_pf_read_etc;
        ap->pf_ops.dry_run_file      = qnx_pf_dry_run_file;
        ap->pf_ops.apply_file        = qnx_pf_apply_file;
        ap->pf_ops.user              = ap;
    }
#endif
    ap->wpa_cmd_fn   = c->wpa_cmd_fn;
    ap->wpa_cmd_user = c->wpa_cmd_user;

    /* Seed default AP info so IP/subnet/ports are always initialized */
    snprintf(ap->info.iface, sizeof(ap->info.iface), "%s", ap->iface);
    snprintf(ap->info.ip_addr, sizeof(ap->info.ip_addr), "%s", ap->default_ip);
    iccoa_wifi_derive_subnet_24(ap->info.ip_addr, ap->info.subnet_cidr);
    ap->info.auth_port = ap->auth_port;
    ap->info.rtp_port  = ap->rtp_port;

    wifi_lock_init(&ap->lock);
    return ap;
}

void iccoa_wifi_ap_destroy(iccoa_wifi_ap_t *ap) {
    if (!ap) return;
    if (ap->bcm2_scan_backed_off) {
        (void)iccoa_wifi_ap_set_bcm2_scan_suppress(ap, false);
    }
    wifi_lock_destroy(&ap->lock);
    free(ap);
}

int iccoa_wifi_ap_refresh_info(iccoa_wifi_ap_t *ap, iccoa_wifi_ap_info_t *out) {
    if (!ap) return ICCOA_ERR_INVAL;

    /* Auto-discovery: try primary (/tmp/ap.config.bcm0), then fallback (/tmp/ap.config.bcm1).
     * Match first file whose `interface=` equals target iface (bcm0) and carries valid ssid+psk. */
    const char *cands[2];
    int n_cands = 0;
    cands[n_cands++] = ap->ap_conf_path;
    if (ap->ap_conf_fallback_path[0] != '\0' &&
        strcmp(ap->ap_conf_fallback_path, ap->ap_conf_path) != 0) {
        cands[n_cands++] = ap->ap_conf_fallback_path;
    }

    iccoa_wifi_ap_info_t info;
    memset(&info, 0, sizeof(info));
    int rc = ICCOA_ERR_NOT_FOUND;
    bool matched = false;

    for (int i = 0; i < n_cands; i++) {
        iccoa_wifi_ap_info_t cand;
        int crc = iccoa_wifi_ap_read_conf_file(cands[i], &cand);
        bool iface_ok = (cand.iface[0] == '\0' || strcmp(cand.iface, ap->iface) == 0);
        if (crc == ICCOA_OK && cand.valid && iface_ok) {
            info    = cand;
            rc      = ICCOA_OK;
            matched = true;
            break;
        }
        /* Keep best diagnostic result if no candidate matches cleanly */
        if (i == 0 || (rc == ICCOA_ERR_NOT_FOUND && crc != ICCOA_ERR_NOT_FOUND && iface_ok)) {
            info = cand;
            rc   = iface_ok ? crc : ICCOA_ERR_NOT_FOUND;
        }
    }
    if (!matched && info.iface[0] == '\0') {
        snprintf(info.iface, sizeof(info.iface), "%s", ap->iface);
    } else if (matched && info.iface[0] == '\0') {
        snprintf(info.iface, sizeof(info.iface), "%s", ap->iface);
    }
    info.auth_port = ap->auth_port;
    info.rtp_port  = ap->rtp_port;

    char live_ip[32];
    char live_bssid[18];
    uint8_t live_mac[6];
    int qrc = iccoa_wifi_ap_query_iface_addr(info.iface, live_ip, sizeof(live_ip),
                                             live_bssid, sizeof(live_bssid), live_mac);
    if (qrc == ICCOA_OK && live_ip[0] != '\0') {
        snprintf(info.ip_addr, sizeof(info.ip_addr), "%s", live_ip);
    } else {
        snprintf(info.ip_addr, sizeof(info.ip_addr), "%s", ap->default_ip);
    }
    iccoa_wifi_derive_subnet_24(info.ip_addr, info.subnet_cidr);

    if (!info.has_bssid && qrc == ICCOA_OK && live_bssid[0] != '\0') {
        snprintf(info.bssid, sizeof(info.bssid), "%s", live_bssid);
        memcpy(info.bssid_bytes, live_mac, 6u);
        info.has_bssid = true;
    }

    bool should_log = false;
    wifi_lock(&ap->lock);
    if (rc == ICCOA_OK) {
        const char *old_path  = ap->info.conf_path[0] ? ap->info.conf_path : ap->ap_conf_path;
        const char *new_path  = info.conf_path[0] ? info.conf_path : ap->ap_conf_path;
        const char *old_bssid = ap->info.has_bssid ? ap->info.bssid : "";
        const char *new_bssid = info.has_bssid ? info.bssid : "";
        if (!ap->info_loaded_once ||
            strcmp(old_path, new_path) != 0 ||
            strcmp(ap->info.iface, info.iface) != 0 ||
            strcmp(ap->info.ssid, info.ssid) != 0 ||
            strcmp(ap->info.psk, info.psk) != 0 ||
            ap->info.channel != info.channel ||
            ap->info.freq_mhz != info.freq_mhz ||
            strcmp(ap->info.ip_addr, info.ip_addr) != 0 ||
            ap->info.has_bssid != info.has_bssid ||
            strcmp(old_bssid, new_bssid) != 0 ||
            ap->info.ssid_hidden != info.ssid_hidden) {
            should_log = true;
        }
        ap->info_loaded_once = true;
    } else {
        ap->info_loaded_once = false;
    }
    ap->info = info;
    wifi_unlock(&ap->lock);

    if (out) {
        *out = info;
    }

    if (rc == ICCOA_OK && should_log) {
        const char *band = (info.freq_mhz >= 5000u) ? "5GHz"
                         : ((info.freq_mhz >= 2400u) ? "2.4GHz" : "unknown");
        /* Privacy guard: NEVER log plaintext wpa_passphrase! */
        ICCOA_LOGI(TAG, "Loaded SoftAP %s from '%s': ssid='%s' band=%s ch=%d(%uMHz) ip=%s bssid=%s hidden=%d psk_len=%u",
                   info.iface, info.conf_path[0] ? info.conf_path : ap->ap_conf_path,
                   info.ssid, band, info.channel, (unsigned)info.freq_mhz,
                   info.ip_addr, info.has_bssid ? info.bssid : "unknown",
                   info.ssid_hidden ? 1 : 0, (unsigned)strlen(info.psk));
    }
    return rc;
}

int iccoa_wifi_ap_get_info(const iccoa_wifi_ap_t *ap, iccoa_wifi_ap_info_t *out) {
    if (!ap || !out) return ICCOA_ERR_INVAL;
    iccoa_wifi_ap_t *mut = (iccoa_wifi_ap_t *)ap;
    wifi_lock(&mut->lock);
    *out = ap->info;
    wifi_unlock(&mut->lock);
    return out->valid ? ICCOA_OK : ICCOA_ERR_NOT_FOUND;
}

/* ============================================================================
 * 5. PF Atomic RAM Merge & 30s Keepalive Enforcement
 * ============================================================================ */

static void log_pf_err_snippet(const char *err_path, const char *stage, bool strip_q) {
    char err_buf[512];
    size_t n = wifi_read_file_buf(err_path, err_buf, sizeof(err_buf));
    for (size_t i = 0u; i < n; i++) {
        if (err_buf[i] == '\r' || err_buf[i] == '\n') err_buf[i] = ' ';
    }
    ICCOA_LOGW(TAG, "pfctl %s failed (strip_queues=%d): %s",
               stage, strip_q ? 1 : 0, (n > 0u) ? err_buf : "(no stderr)");
}

static bool wifi_pf_err_is_altq_busy(const char *err_path) {
    char err_buf[512];
    if (wifi_read_file_buf(err_path, err_buf, sizeof(err_buf)) == 0u) {
        return false;
    }
    return ascii_contains_ci(err_buf, "DIOCADDALTQ") ||
           ascii_contains_ci(err_buf, "Resource busy");
}

static bool wifi_pf_boot_is_ready(iccoa_wifi_ap_t *ap, uint64_t now_ms) {
    if (ap->pf_boot_defer_ms == 0u) {
        return true;
    }
    if (ap->startup_flag_path[0] != '\0') {
        struct stat st;
        if (stat(ap->startup_flag_path, &st) == 0) {
            return true;
        }
    }
    wifi_lock(&ap->lock);
    if (!ap->has_boot_t0) {
        ap->boot_t0_ms  = now_ms;
        ap->has_boot_t0 = true;
    }
    uint64_t t0 = ap->boot_t0_ms;
    wifi_unlock(&ap->lock);
    return (now_ms >= t0 && (now_ms - t0) >= (uint64_t)ap->pf_boot_defer_ms);
}

static int wifi_pf_ensure_internal(iccoa_wifi_ap_t *ap, uint64_t now_ms, bool allow_boot_defer) {
    if (!ap) return ICCOA_ERR_INVAL;
    if (!ap->has_custom_pf_ops || !ap->pf_ops.read_live_rules ||
        !ap->pf_ops.dry_run_file || !ap->pf_ops.apply_file) {
        return ICCOA_ERR_UNSUPPORTED;
    }

    if (allow_boot_defer && !wifi_pf_boot_is_ready(ap, now_ms)) {
        wifi_lock(&ap->lock);
        bool first_defer = !ap->pf_boot_deferred;
        ap->pf_boot_deferred = true;
        ap->stats.pf_boot_defers++;
        wifi_unlock(&ap->lock);
        if (first_defer) {
            ICCOA_LOGI(TAG, "PF early-boot defer active: waiting for '%s' or %ums uptime before first pfctl -f (ALTQ-safe)",
                       ap->startup_flag_path[0] ? ap->startup_flag_path : "(timer)",
                       (unsigned)ap->pf_boot_defer_ms);
        }
        return ICCOA_ERR_AGAIN;
    }

    char iface[32];
    char subnet[32];
    uint16_t auth_port = ap->auth_port;
    uint16_t rtp_port  = ap->rtp_port;

    wifi_lock(&ap->lock);
    ap->pf_boot_deferred = false;
    snprintf(iface, sizeof(iface), "%s", ap->info.iface[0] ? ap->info.iface : ap->iface);
    snprintf(subnet, sizeof(subnet), "%s",
             ap->info.subnet_cidr[0] ? ap->info.subnet_cidr : ICCOA_WIFI_AP_DEFAULT_SUBNET);
    ap->stats.pf_checks++;
    wifi_unlock(&ap->lock);

    static const size_t k_live_r_cap = 65536u;
    static const size_t k_live_n_cap = 8192u;
    static const size_t k_etc_pf_cap = 32768u;
    static const size_t k_merged_cap = 98304u;

    char *live_r = (char *)malloc(k_live_r_cap);
    char *live_n = (char *)malloc(k_live_n_cap);
    char *etc_pf = (char *)malloc(k_etc_pf_cap);
    char *merged = (char *)malloc(k_merged_cap);
    if (!live_r || !live_n || !etc_pf || !merged) {
        free(live_r);
        free(live_n);
        free(etc_pf);
        free(merged);
        return ICCOA_ERR_NOMEM;
    }
    live_r[0] = '\0';
    live_n[0] = '\0';
    etc_pf[0] = '\0';
    merged[0] = '\0';

    int rrc = ap->pf_ops.read_live_rules(ap->pf_ops.user, live_r, k_live_r_cap);
    if (rrc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "pfctl -sr failed (rc=%s) -> refusing to overwrite PF (preserving OEM & HiCar rules)",
                   iccoa_err_str(rrc));
        free(live_r);
        free(live_n);
        free(etc_pf);
        free(merged);
        return rrc;
    }
    if (!iccoa_wifi_pf_has_effective_rules(live_r)) {
        ICCOA_LOGW(TAG, "pfctl -sr returned empty/no effective rules -> refusing to overwrite PF (preserving OEM & HiCar rules)");
        free(live_r);
        free(live_n);
        free(etc_pf);
        free(merged);
        return ICCOA_ERR_IO;
    }

    /* Fast path: both 57209/TCP and 15550/{TCP,UDP} already active on iface -> zero reload! */
    if (iccoa_wifi_pf_has_iccoa_rules(live_r, iface, auth_port, rtp_port)) {
        wifi_lock(&ap->lock);
        ap->pf_altq_deferred  = false;
        ap->altq_busy_retries = 0u;
        wifi_unlock(&ap->lock);
        free(live_r);
        free(live_n);
        free(etc_pf);
        free(merged);
        return ICCOA_OK;
    }

    if (ap->pf_ops.read_live_nat) {
        int nrc = ap->pf_ops.read_live_nat(ap->pf_ops.user, live_n, k_live_n_cap);
        if (nrc != ICCOA_OK) {
            ICCOA_LOGW(TAG, "pfctl -sn failed (rc=%s) -> refusing to overwrite PF (preserving OEM NAT/RDR rules)",
                       iccoa_err_str(nrc));
            free(live_r);
            free(live_n);
            free(etc_pf);
            free(merged);
            return nrc;
        }
    }
    if (ap->pf_ops.read_etc_pf) {
        (void)ap->pf_ops.read_etc_pf(ap->pf_ops.user, etc_pf, k_etc_pf_cap);
    }

    /* Two-pass strategy:
     *   Pass 0 (strip_queues=false): only if /etc/pf.conf provides valid altq definitions.
     *     On transient DIOCADDALTQ: Resource busy, defer retry (up to 3x) to preserve OEM ALTQ!
     *   Pass 1 (strip_queues=true) : strips queue(...) & omits altq/queue (safe fallback). */
    bool etc_has_altq = (strstr(etc_pf, "altq ") != NULL);
    int start_pass = etc_has_altq ? 0 : 1;
    int final_rc = ICCOA_ERR_PROTO;
    bool altq_deferred_now = false;

    for (int pass = start_pass; pass <= 1; pass++) {
        bool strip_q = (pass == 1);
        int brc = iccoa_wifi_pf_build_merged_conf(etc_pf, live_r, live_n,
                                                  iface, subnet, auth_port, rtp_port,
                                                  strip_q, merged, k_merged_cap);
        if (brc != ICCOA_OK) {
            ICCOA_LOGW(TAG, "PF merge build failed (strip_queues=%d rc=%s)",
                       strip_q ? 1 : 0, iccoa_err_str(brc));
            continue;
        }

        size_t mlen = strlen(merged);
        if (!wifi_write_flat_file(ap->pf_tmp_path, merged, mlen)) {
            ICCOA_LOGE(TAG, "Failed writing flat PF file %s", ap->pf_tmp_path);
            final_rc = ICCOA_ERR_IO;
            break;
        }

        /* Mandatory dry-run syntax validation BEFORE applying live rules! */
        wifi_remove_flat_file(ap->pf_err_path);
        if (ap->pf_ops.dry_run_file(ap->pf_ops.user, ap->pf_tmp_path, ap->pf_err_path) != ICCOA_OK) {
            log_pf_err_snippet(ap->pf_err_path, "-nf", strip_q);
            (void)wifi_write_flat_file(ap->pf_fail_path, merged, mlen);
            wifi_remove_flat_file(ap->pf_tmp_path);
            continue;
        }

        wifi_remove_flat_file(ap->pf_err_path);
        int arc = ap->pf_ops.apply_file(ap->pf_ops.user, ap->pf_tmp_path, ap->pf_err_path);
        wifi_remove_flat_file(ap->pf_tmp_path);
        if (arc == ICCOA_OK) {
            wifi_remove_flat_file(ap->pf_err_path);
            wifi_remove_flat_file(ap->pf_fail_path);
            wifi_lock(&ap->lock);
            ap->stats.pf_reloads_ok++;
            ap->pf_altq_deferred  = false;
            ap->altq_busy_retries = 0u;
            wifi_unlock(&ap->lock);
            ICCOA_LOGI(TAG, "PF incremental merge applied OK on %s (%s ports %u/tcp,%u/{tcp,udp} strip_q=%d)",
                       iface, subnet, (unsigned)auth_port, (unsigned)rtp_port, strip_q ? 1 : 0);
            final_rc = ICCOA_OK;
            break;
        } else {
            log_pf_err_snippet(ap->pf_err_path, "-f", strip_q);
            if (!strip_q && wifi_pf_err_is_altq_busy(ap->pf_err_path)) {
                uint32_t attempt = 0u;
                bool can_defer = false;
                wifi_lock(&ap->lock);
                if (ap->altq_busy_retries < ICCOA_WIFI_PF_ALTQ_MAX_DEFERS) {
                    ap->altq_busy_retries++;
                    attempt = ap->altq_busy_retries;
                    ap->pf_altq_deferred    = true;
                    ap->pf_altq_retry_at_ms = now_ms + (uint64_t)ap->pf_altq_retry_ms;
                    ap->stats.pf_altq_defers++;
                    can_defer = true;
                }
                wifi_unlock(&ap->lock);
                if (can_defer) {
                    ICCOA_LOGW(TAG, "PF DIOCADDALTQ busy (attempt %u/%u) -> deferring retry by %ums to preserve OEM ALTQ (no strip_q=1 fallback yet)",
                               (unsigned)attempt, (unsigned)ICCOA_WIFI_PF_ALTQ_MAX_DEFERS,
                               (unsigned)ap->pf_altq_retry_ms);
                    final_rc          = ICCOA_ERR_AGAIN;
                    altq_deferred_now = true;
                    break;
                }
            }
            (void)wifi_write_flat_file(ap->pf_fail_path, merged, mlen);
        }
    }

    if (final_rc != ICCOA_OK && !altq_deferred_now) {
        wifi_lock(&ap->lock);
        ap->stats.pf_reloads_fail++;
        wifi_unlock(&ap->lock);
        ICCOA_LOGE(TAG, "PF merge aborted safely (err saved at %s, candidate at %s)",
                   ap->pf_err_path, ap->pf_fail_path);
    }

    free(live_r);
    free(live_n);
    free(etc_pf);
    free(merged);
    return final_rc;
}

int iccoa_wifi_ap_ensure_pf_rules(iccoa_wifi_ap_t *ap) {
    return wifi_pf_ensure_internal(ap, iccoa_monotonic_ms(), true);
}

int iccoa_wifi_ap_check_pf_keepalive(iccoa_wifi_ap_t *ap, uint64_t now_ms) {
    if (!ap) return ICCOA_ERR_INVAL;

    wifi_lock(&ap->lock);
    bool due = false;
    if (!ap->has_pf_check || now_ms < ap->last_pf_check_ms) {
        due = true;
    } else if (ap->pf_altq_deferred) {
        due = (now_ms >= ap->pf_altq_retry_at_ms);
    } else if (ap->pf_boot_deferred) {
        due = ((now_ms - ap->last_pf_check_ms) >= 1000u);
    } else {
        due = ((now_ms - ap->last_pf_check_ms) >= (uint64_t)ap->pf_keepalive_ms);
    }
    if (due) {
        ap->last_pf_check_ms = now_ms;
        ap->has_pf_check     = true;
    }
    wifi_unlock(&ap->lock);

    if (!due) {
        return ICCOA_OK;
    }
    return wifi_pf_ensure_internal(ap, now_ms, true);
}

/* ============================================================================
 * 6. Non-Blocking touareg_castd Stop & bcm2 wpa_ctrl Scan Backoff
 * ============================================================================ */

int iccoa_wifi_ap_stop_castd(iccoa_wifi_ap_t *ap) {
    if (!ap) return ICCOA_ERR_INVAL;
    wifi_ensure_wsa();

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(ap->castd_port);
    if (inet_pton(AF_INET, ap->castd_host, &addr.sin_addr) != 1) {
        return ICCOA_ERR_INVAL;
    }

    char req[160];
    int rlen = snprintf(req, sizeof(req),
                        "GET /stop HTTP/1.1\r\n"
                        "Host: %s:%u\r\n"
                        "Connection: close\r\n\r\n",
                        ap->castd_host, (unsigned)ap->castd_port);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        return ICCOA_ERR_OVERFLOW;
    }

#ifdef _WIN32
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return ICCOA_ERR_IO;

    u_long nb = 1u;
    (void)ioctlsocket(fd, FIONBIO, &nb);

    int crc = connect(fd, (const struct sockaddr *)&addr, (int)sizeof(addr));
    if (crc == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            closesocket(fd);
            return ICCOA_ERR_NOT_FOUND;
        }
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(fd, &wfds);
        FD_SET(fd, &efds);
        struct timeval tv;
        tv.tv_sec  = 0;
        tv.tv_usec = 200000; /* 200ms non-blocking ceiling */
        int sel = select(0, NULL, &wfds, &efds, &tv);
        if (sel <= 0 || FD_ISSET(fd, &efds)) {
            closesocket(fd);
            return (sel == 0) ? ICCOA_ERR_TIMEOUT : ICCOA_ERR_NOT_FOUND;
        }
        int so_err = 0;
        int slen = (int)sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) != 0 || so_err != 0) {
            closesocket(fd);
            return ICCOA_ERR_NOT_FOUND;
        }
    }

    (void)send(fd, req, rlen, 0);

    /* Brief non-blocking drain so server sees clean shutdown */
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval rtv;
    rtv.tv_sec  = 0;
    rtv.tv_usec = 100000;
    if (select(0, &rfds, NULL, NULL, &rtv) > 0) {
        char sink[256];
        (void)recv(fd, sink, (int)sizeof(sink), 0);
    }
    closesocket(fd);
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return ICCOA_ERR_IO;

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }

    int crc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (crc < 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return ICCOA_ERR_NOT_FOUND;
        }
        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = POLLOUT;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, 200);
        if (prc <= 0) {
            close(fd);
            return (prc == 0) ? ICCOA_ERR_TIMEOUT : ICCOA_ERR_IO;
        }
        int so_err = 0;
        socklen_t slen = (socklen_t)sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return ICCOA_ERR_NOT_FOUND;
        }
    }

#ifdef MSG_NOSIGNAL
    (void)send(fd, req, (size_t)rlen, MSG_NOSIGNAL);
#else
    (void)send(fd, req, (size_t)rlen, 0);
#endif

    struct pollfd rpfd;
    rpfd.fd      = fd;
    rpfd.events  = POLLIN;
    rpfd.revents = 0;
    if (poll(&rpfd, 1, 100) > 0) {
        char sink[256];
        (void)recv(fd, sink, sizeof(sink), 0);
    }
    close(fd);
#endif

    wifi_lock(&ap->lock);
    ap->stats.castd_stops_sent++;
    wifi_unlock(&ap->lock);
    ICCOA_LOGI(TAG, "Sent non-blocking GET /stop to castd (%s:%u)",
               ap->castd_host, (unsigned)ap->castd_port);
    return ICCOA_OK;
}

/* Non-blocking wpa_supplicant/bcm2 UNIX DGRAM command dispatcher (<0.1ms, ZERO system() calls!).
 * Uses injectable wpa_cmd_fn when configured (for deterministic host tests). */
static int wifi_send_bcm2_wpa_cmd(iccoa_wifi_ap_t *ap, const char *cmd,
                                  int wait_reply_ms, bool log_info) {
    if (!ap || !cmd || cmd[0] == '\0') return ICCOA_ERR_INVAL;

    char reply[64];
    reply[0] = '\0';

    if (ap->wpa_cmd_fn) {
        int hrc = ap->wpa_cmd_fn(ap->wpa_cmd_user, ap->wpa_bcm2_ctrl_path,
                                 cmd, reply, sizeof(reply));
        wifi_lock(&ap->lock);
        if (hrc == ICCOA_OK) {
            ap->stats.wpa_cmds_ok++;
        } else {
            ap->stats.wpa_cmds_fail++;
        }
        wifi_unlock(&ap->lock);
        if (hrc == ICCOA_OK) {
            if (log_info) {
                ICCOA_LOGI(TAG, "wpa_ctrl %s: '%s' -> '%s'",
                           ap->wpa_bcm2_ctrl_path, cmd, reply[0] ? reply : "OK");
            } else {
                ICCOA_LOGD(TAG, "wpa_ctrl %s: '%s' -> '%s'",
                           ap->wpa_bcm2_ctrl_path, cmd, reply[0] ? reply : "OK");
            }
        }
        return hrc;
    }

#ifdef _WIN32
    (void)wait_reply_ms;
    (void)log_info;
    return ICCOA_ERR_UNSUPPORTED;
#else
    struct stat st;
    if (stat(ap->wpa_bcm2_ctrl_path, &st) != 0) {
        ICCOA_LOGD(TAG, "wpa_ctrl socket %s absent -> skipping '%s'",
                   ap->wpa_bcm2_ctrl_path, cmd);
        return ICCOA_ERR_NOT_FOUND;
    }

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        wifi_lock(&ap->lock);
        ap->stats.wpa_cmds_fail++;
        wifi_unlock(&ap->lock);
        return ICCOA_ERR_IO;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }

    /* QNX /tmp RAMFS safe flat client socket path (NO subdirectories under /tmp!) */
    wifi_lock(&ap->lock);
    uint32_t seq = ++ap->wpa_seq;
    wifi_unlock(&ap->lock);

    char local_path[96];
    snprintf(local_path, sizeof(local_path), "/tmp/iccoa_wpactrl_%lld_%u",
             (long long)wifi_get_pid(), (unsigned)seq);
    (void)unlink(local_path);

    struct sockaddr_un local_addr;
    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sun_family = AF_UNIX;
    snprintf(local_addr.sun_path, sizeof(local_addr.sun_path), "%s", local_path);

    if (bind(fd, (const struct sockaddr *)&local_addr, (socklen_t)sizeof(local_addr)) != 0) {
        ICCOA_LOGW(TAG, "wpa_ctrl bind(%s) failed errno=%d (degrading gracefully)",
                   local_path, errno);
        close(fd);
        (void)unlink(local_path);
        wifi_lock(&ap->lock);
        ap->stats.wpa_cmds_fail++;
        wifi_unlock(&ap->lock);
        return ICCOA_ERR_IO;
    }

    struct sockaddr_un dst_addr;
    memset(&dst_addr, 0, sizeof(dst_addr));
    dst_addr.sun_family = AF_UNIX;
    snprintf(dst_addr.sun_path, sizeof(dst_addr.sun_path), "%s", ap->wpa_bcm2_ctrl_path);

    size_t clen = strlen(cmd);
    ssize_t sent = sendto(fd, cmd, clen, 0,
                          (const struct sockaddr *)&dst_addr, (socklen_t)sizeof(dst_addr));
    if (sent != (ssize_t)clen) {
        ICCOA_LOGW(TAG, "wpa_ctrl sendto(%s, '%s') failed errno=%d",
                   ap->wpa_bcm2_ctrl_path, cmd, errno);
        close(fd);
        (void)unlink(local_path);
        wifi_lock(&ap->lock);
        ap->stats.wpa_cmds_fail++;
        wifi_unlock(&ap->lock);
        return ICCOA_ERR_IO;
    }

    if (wait_reply_ms > 0) {
        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, wait_reply_ms) > 0) {
            ssize_t rn = recv(fd, reply, sizeof(reply) - 1u, 0);
            if (rn > 0) {
                reply[rn] = '\0';
                (void)trim_inplace(reply);
            }
        }
    }

    close(fd);
    (void)unlink(local_path);

    wifi_lock(&ap->lock);
    ap->stats.wpa_cmds_ok++;
    wifi_unlock(&ap->lock);

    if (log_info) {
        ICCOA_LOGI(TAG, "wpa_ctrl %s: '%s' -> '%s'",
                   ap->wpa_bcm2_ctrl_path, cmd, reply[0] ? reply : "(nonblock)");
    } else {
        ICCOA_LOGD(TAG, "wpa_ctrl %s: '%s' -> '%s'",
                   ap->wpa_bcm2_ctrl_path, cmd, reply[0] ? reply : "(nonblock)");
    }
    return ICCOA_OK;
#endif
}

int iccoa_wifi_ap_set_bcm2_scan_interval(iccoa_wifi_ap_t *ap, int interval_sec) {
    if (!ap || interval_sec <= 0) return ICCOA_ERR_INVAL;
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "SCAN_INTERVAL %d", interval_sec);
    int rc = wifi_send_bcm2_wpa_cmd(ap, cmd, 5, true);
    if (rc == ICCOA_OK) {
        wifi_lock(&ap->lock);
        ap->bcm2_scan_backed_off       = (interval_sec >= ICCOA_WIFI_BCM2_SCAN_STREAMING_SEC);
        ap->stats.bcm2_scan_backed_off = ap->bcm2_scan_backed_off;
        wifi_unlock(&ap->lock);
    }
    return rc;
}

int iccoa_wifi_ap_set_bcm2_scan_suppress(iccoa_wifi_ap_t *ap, bool suppress) {
    if (!ap) return ICCOA_ERR_INVAL;
    const char *ap_scan_cmd = suppress ? "AP_SCAN 0" : "AP_SCAN 1";
    char intv_cmd[64];
    snprintf(intv_cmd, sizeof(intv_cmd), "SCAN_INTERVAL %d",
             suppress ? ICCOA_WIFI_BCM2_SCAN_STREAMING_SEC : ICCOA_WIFI_BCM2_SCAN_IDLE_SEC);

    int rc1 = wifi_send_bcm2_wpa_cmd(ap, ap_scan_cmd, 5, true);
    int rc2 = wifi_send_bcm2_wpa_cmd(ap, intv_cmd, 5, true);
    int rc = (rc1 == ICCOA_OK) ? rc2 : rc1;
    if (rc1 == ICCOA_OK || rc2 == ICCOA_OK) {
        wifi_lock(&ap->lock);
        ap->bcm2_scan_backed_off       = suppress;
        ap->stats.bcm2_scan_backed_off = suppress;
        wifi_unlock(&ap->lock);
    }
    return rc;
}

int iccoa_wifi_ap_refresh_bcm2_scan_suppress(iccoa_wifi_ap_t *ap) {
    if (!ap) return ICCOA_ERR_INVAL;
    char intv_cmd[64];
    snprintf(intv_cmd, sizeof(intv_cmd), "SCAN_INTERVAL %d", ICCOA_WIFI_BCM2_SCAN_STREAMING_SEC);
    /* Zero-wait pure non-blocking UNIX DGRAM sendto (<0.1ms) for 15s streaming keepalive */
    int rc1 = wifi_send_bcm2_wpa_cmd(ap, "AP_SCAN 0", 0, false);
    int rc2 = wifi_send_bcm2_wpa_cmd(ap, intv_cmd, 0, false);
    if (rc1 == ICCOA_OK || rc2 == ICCOA_OK) {
        wifi_lock(&ap->lock);
        ap->bcm2_scan_backed_off       = true;
        ap->stats.bcm2_scan_backed_off = true;
        wifi_unlock(&ap->lock);
    }
    return (rc1 == ICCOA_OK) ? rc2 : rc1;
}

/* ============================================================================
 * 7. Symmetric Multi-Ecosystem Interlocks & /tmp/proj_owner.state
 * ============================================================================ */

static bool check_fresh_flag_file(const char *path, int max_age_sec) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;

    time_t now = time(NULL);
    int64_t age = (int64_t)now - (int64_t)st.st_mtime;
    if (age > (int64_t)max_age_sec || age < -(int64_t)max_age_sec) {
        return false;
    }

    char buf[64];
    size_t n = wifi_read_file_buf(path, buf, sizeof(buf));
    if (n == 0u) {
        return true; /* Empty freshly-touched flag file counts as active */
    }
    const char *p = buf;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p[0] == '0' && (p[1] == '\0' || isspace((unsigned char)p[1]))) {
        return false;
    }
    return true;
}

/* Golden C-side wired + wireless CarPlay truth: /tmp/cl_status (rx=1 && mtime <= 6s).
 * NEVER reads sticky carPlayYield! */
static bool check_cl_status_carplay_rx(const char *path, int max_age_sec) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    time_t now = time(NULL);
    int64_t age = (int64_t)now - (int64_t)st.st_mtime;
    if (age > (int64_t)max_age_sec || age < -(int64_t)max_age_sec) {
        return false;
    }
    char buf[1024];
    if (wifi_read_file_buf(path, buf, sizeof(buf)) == 0u) return false;
    const char *p = buf;
    while ((p = strstr(p, "rx=1")) != NULL) {
        bool left_ok  = (p == buf) || isspace((unsigned char)p[-1]);
        char rc       = p[4];
        bool right_ok = (rc == '\0') || isspace((unsigned char)rc);
        if (left_ok && right_ok) {
            return true;
        }
        p += 4;
    }
    return false;
}

/* Authoritative bridge state check (4096B buffer; strictly ignores sticky carPlayYield!). */
static bool check_bridge_real_carplay(const char *path, int max_age_sec) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    time_t now = time(NULL);
    if (now > st.st_mtime && (now - st.st_mtime) > (time_t)max_age_sec) {
        return false;
    }

    char buf[4096];
    if (wifi_read_file_buf(path, buf, sizeof(buf)) == 0u) return false;

    const char *p = buf;
    while (*p != '\0') {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0u && p[len - 1u] == '\r') len--;

        char line[256];
        size_t copy_len = (len < sizeof(line) - 1u) ? len : (sizeof(line) - 1u);
        memcpy(line, p, copy_len);
        line[copy_len] = '\0';

        /* Intentionally NEVER reads `carPlayYield=` (known sticky OEM flag)! */
        if (strncmp(line, "real_carplay_busy=", 18u) == 0) {
            const char *val = line + 18u;
            if (strncmp(val, "true", 4u) == 0 || val[0] == '1') {
                return true;
            }
        } else if (strncmp(line, "native59=", 9u) == 0) {
            if (ascii_contains_ci(line + 9u, "carplay")) {
                return true;
            }
        } else if (strncmp(line, "current_view=", 13u) == 0) {
            if (strstr(line + 13u, "Cm_0409") != NULL) {
                return true;
            }
        }

        if (!eol) break;
        p = eol + 1;
    }
    return false;
}

void iccoa_wifi_ap_set_carplay_hint(iccoa_wifi_ap_t *ap, bool active) {
    if (!ap) return;
    wifi_lock(&ap->lock);
    ap->carplay_hint = active;
    wifi_unlock(&ap->lock);
}

void iccoa_wifi_ap_set_usb_apple_present(iccoa_wifi_ap_t *ap, bool present) {
    if (!ap) return;
    wifi_lock(&ap->lock);
    ap->usb_apple_present = present;
    wifi_unlock(&ap->lock);
}

bool iccoa_wifi_ap_is_hicar_active(const iccoa_wifi_ap_t *ap) {
    if (!ap) return false;
    return check_fresh_flag_file(ap->hicar_active_path, ap->active_stale_sec);
}

bool iccoa_wifi_ap_is_carplay_active(const iccoa_wifi_ap_t *ap) {
    if (!ap) return false;
    iccoa_wifi_ap_t *mut = (iccoa_wifi_ap_t *)ap;
    wifi_lock(&mut->lock);
    bool mem_active = ap->carplay_hint || ap->usb_apple_present;
    wifi_unlock(&mut->lock);
    if (mem_active) return true;

    if (check_fresh_flag_file(ap->carplay_active_path, ap->active_stale_sec)) {
        return true;
    }
    if (check_cl_status_carplay_rx(ap->cl_status_path, ap->active_stale_sec)) {
        return true;
    }
    if (check_bridge_real_carplay(ap->bridge_state_path, ap->bridge_stale_sec)) {
        return true;
    }
    return false;
}

static int parse_bridge_backlight_file(const char *path, int max_age_sec) {
    if (!path || path[0] == '\0') return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    time_t now = time(NULL);
    if (now > st.st_mtime && (now - st.st_mtime) > (time_t)max_age_sec) {
        return -1;
    }

    char buf[4096];
    if (wifi_read_file_buf(path, buf, sizeof(buf)) == 0u) return -1;

    int bl_on     = -1;
    int bl_paused = 0;

    const char *p = buf;
    while (*p != '\0') {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0u && p[len - 1u] == '\r') len--;

        char line[256];
        size_t copy_len = (len < sizeof(line) - 1u) ? len : (sizeof(line) - 1u);
        memcpy(line, p, copy_len);
        line[copy_len] = '\0';

        if (strncmp(line, "backlight=", 10u) == 0) {
            const char *val = line + 10u;
            while (*val == ' ' || *val == '\t') val++;
            if (strncmp(val, "true", 4u) == 0 || val[0] == '1') {
                bl_on = 1;
            } else if (strncmp(val, "false", 5u) == 0 || val[0] == '0') {
                bl_on = 0;
            }
        } else if (strncmp(line, "backlight_paused=", 17u) == 0) {
            const char *val = line + 17u;
            while (*val == ' ' || *val == '\t') val++;
            if (strncmp(val, "true", 4u) == 0 || val[0] == '1') {
                bl_paused = 1;
            }
        }

        if (!eol) break;
        p = eol + 1;
    }

    if (bl_paused == 1) {
        return 0;
    }
    return bl_on;
}

int iccoa_wifi_ap_read_bridge_backlight(const iccoa_wifi_ap_t *ap) {
    if (!ap) return -1;
    int rc = parse_bridge_backlight_file(ap->bridge_state_path, ap->bridge_stale_sec);
    if (rc >= 0) {
        return rc;
    }
    if (strcmp(ap->bridge_state_path, ICCOA_WIFI_BRIDGE_STATE_PATH) == 0) {
        return parse_bridge_backlight_file(ICCOA_WIFI_BRIDGE_STATE_ALT_PATH, ap->bridge_stale_sec);
    }
    return -1;
}

bool iccoa_wifi_ap_is_sleep_power_off(const iccoa_wifi_ap_t *ap, bool veh_power_off) {
    if (!veh_power_off) {
        return false;
    }
    /* Real P2878 parked test: ClampS=false sends POWER_OFF, yet screen backlight=true!
     * Allow BLE advertising & wireless standby whenever screen backlight is confirmed ON;
     * hard-pause BLE only on true black-screen sleep (backlight=false/paused or unknown). */
    if (ap && iccoa_wifi_ap_read_bridge_backlight(ap) == 1) {
        return false;
    }
    return true;
}

int iccoa_wifi_ap_owner_read(const iccoa_wifi_ap_t *ap, iccoa_proj_owner_t *out) {
    if (!ap || !out) return ICCOA_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    struct stat st;
    if (stat(ap->proj_owner_path, &st) != 0) {
        return ICCOA_ERR_NOT_FOUND;
    }

    char buf[256];
    if (wifi_read_file_buf(ap->proj_owner_path, buf, sizeof(buf)) == 0u) {
        return ICCOA_ERR_NOT_FOUND;
    }

    out->present = true;
    const char *p = buf;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '\0') break;
        if (strncmp(p, "owner=", 6u) == 0) {
            p += 6;
            size_t n = 0u;
            while (*p != '\0' && !isspace((unsigned char)*p) && n + 1u < sizeof(out->owner)) {
                out->owner[n++] = *p++;
            }
            out->owner[n] = '\0';
        } else if (strncmp(p, "pid=", 4u) == 0) {
            p += 4;
            out->pid = (int64_t)strtoll(p, NULL, 10);
            while (*p != '\0' && !isspace((unsigned char)*p)) p++;
        } else if (strncmp(p, "ts=", 3u) == 0) {
            p += 3;
            out->ts_sec = (int64_t)strtoll(p, NULL, 10);
            while (*p != '\0' && !isspace((unsigned char)*p)) p++;
        } else {
            while (*p != '\0' && !isspace((unsigned char)*p)) p++;
        }
    }

    time_t now = time(NULL);
    int64_t mtime_age = (int64_t)now - (int64_t)st.st_mtime;
    bool mtime_ok = (mtime_age <= (int64_t)ap->active_stale_sec &&
                     mtime_age >= -(int64_t)ap->active_stale_sec);
    bool ts_ok = true;
    if (out->ts_sec > 0) {
        int64_t ts_age = (int64_t)now - out->ts_sec;
        ts_ok = (ts_age <= (int64_t)ap->active_stale_sec &&
                 ts_age >= -(int64_t)ap->active_stale_sec);
    }
    out->fresh = (out->owner[0] != '\0' && mtime_ok && ts_ok);
    return ICCOA_OK;
}

bool iccoa_wifi_owner_is_iccoa(const char *owner_name) {
    if (!owner_name) return false;
    return (strcmp(owner_name, ICCOA_WIFI_OWNER_ICCOA) == 0) ||
           (strncmp(owner_name, "iccoa_", 6u) == 0);
}

uint32_t iccoa_wifi_ap_eval_interlock(iccoa_wifi_ap_t *ap, uint32_t *out_mask) {
    uint32_t mask = ICCOA_INTERLOCK_NONE;
    if (!ap) {
        if (out_mask) *out_mask = mask;
        return mask;
    }

    if (iccoa_wifi_ap_is_carplay_active(ap)) {
        mask |= ICCOA_INTERLOCK_CARPLAY;
    }
    if (iccoa_wifi_ap_is_hicar_active(ap)) {
        mask |= ICCOA_INTERLOCK_HICAR;
    }

    iccoa_proj_owner_t ow;
    if (iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK &&
        ow.fresh && !iccoa_wifi_owner_is_iccoa(ow.owner)) {
        mask |= ICCOA_INTERLOCK_OWNER_OTHER;
    }

    wifi_lock(&ap->lock);
    uint32_t prev = ap->stats.last_interlock_mask;
    ap->stats.last_interlock_mask = mask;
    wifi_unlock(&ap->lock);

    if (prev != mask) {
        ICCOA_LOGI(TAG, "Interlock mask flip 0x%x -> 0x%x (carplay=%d hicar=%d other_owner=%d)",
                   (unsigned)prev, (unsigned)mask,
                   (mask & ICCOA_INTERLOCK_CARPLAY) ? 1 : 0,
                   (mask & ICCOA_INTERLOCK_HICAR) ? 1 : 0,
                   (mask & ICCOA_INTERLOCK_OWNER_OTHER) ? 1 : 0);
    }

    if (out_mask) *out_mask = mask;
    return mask;
}

bool iccoa_wifi_ap_should_yield(iccoa_wifi_ap_t *ap, uint32_t *out_reason_mask) {
    uint32_t mask = iccoa_wifi_ap_eval_interlock(ap, out_reason_mask);
    return (mask != ICCOA_INTERLOCK_NONE);
}

bool iccoa_wifi_ap_should_pause_ble_adv(iccoa_wifi_ap_t *ap) {
    return iccoa_wifi_ap_should_yield(ap, NULL);
}

int iccoa_wifi_ap_owner_try_claim(iccoa_wifi_ap_t *ap, const char *owner_name) {
    if (!ap || !owner_name || owner_name[0] == '\0') {
        return ICCOA_ERR_INVAL;
    }

    /* CarPlay always preempts ICCOA/HiCar; HiCar active file blocks ICCOA claim */
    if (strcmp(owner_name, ICCOA_WIFI_OWNER_CARPLAY) != 0 &&
        iccoa_wifi_ap_is_carplay_active(ap)) {
        wifi_lock(&ap->lock);
        ap->stats.owner_conflicts++;
        wifi_unlock(&ap->lock);
        return ICCOA_ERR_AGAIN;
    }
    if (iccoa_wifi_owner_is_iccoa(owner_name) &&
        iccoa_wifi_ap_is_hicar_active(ap)) {
        wifi_lock(&ap->lock);
        ap->stats.owner_conflicts++;
        wifi_unlock(&ap->lock);
        return ICCOA_ERR_AGAIN;
    }

    iccoa_proj_owner_t cur;
    if (iccoa_wifi_ap_owner_read(ap, &cur) == ICCOA_OK && cur.fresh) {
        bool same_or_iccoa_switch =
            (strcmp(cur.owner, owner_name) == 0) ||
            (iccoa_wifi_owner_is_iccoa(owner_name) && iccoa_wifi_owner_is_iccoa(cur.owner));
        if (!same_or_iccoa_switch) {
            wifi_lock(&ap->lock);
            ap->stats.owner_conflicts++;
            wifi_unlock(&ap->lock);
            ICCOA_LOGW(TAG, "Refusing proj_owner claim for '%s': held by '%s' (pid=%lld)",
                       owner_name, cur.owner, (long long)cur.pid);
            return ICCOA_ERR_AGAIN;
        }
    }

    char line[128];
    int n = snprintf(line, sizeof(line), "owner=%s pid=%lld ts=%lld\n",
                     owner_name, (long long)wifi_get_pid(), (long long)time(NULL));
    if (n <= 0 || (size_t)n >= sizeof(line)) {
        return ICCOA_ERR_OVERFLOW;
    }
    if (!wifi_write_flat_file(ap->proj_owner_path, line, (size_t)n)) {
        return ICCOA_ERR_IO;
    }

    wifi_lock(&ap->lock);
    ap->stats.owner_claims++;
    wifi_unlock(&ap->lock);
    return ICCOA_OK;
}

int iccoa_wifi_ap_owner_heartbeat(iccoa_wifi_ap_t *ap, const char *owner_name) {
    return iccoa_wifi_ap_owner_try_claim(ap, owner_name);
}

void iccoa_wifi_ap_owner_release(iccoa_wifi_ap_t *ap, const char *owner_name) {
    if (!ap || !owner_name || owner_name[0] == '\0') return;
    iccoa_proj_owner_t cur;
    if (iccoa_wifi_ap_owner_read(ap, &cur) == ICCOA_OK && cur.present) {
        bool match = (strcmp(cur.owner, owner_name) == 0) ||
                     (strcmp(owner_name, ICCOA_WIFI_OWNER_ICCOA) == 0 &&
                      iccoa_wifi_owner_is_iccoa(cur.owner));
        if (match) {
            wifi_remove_flat_file(ap->proj_owner_path);
        }
    }
}

/* ============================================================================
 * 8. High-Level Wireless Session Start / End Hooks & Stats
 * ============================================================================ */

int iccoa_wifi_ap_on_session_start(iccoa_wifi_ap_t *ap) {
    if (!ap) return ICCOA_ERR_INVAL;

    uint32_t mask = 0u;
    if (iccoa_wifi_ap_should_yield(ap, &mask)) {
        ICCOA_LOGW(TAG, "Wireless session start blocked by interlock mask=0x%x", (unsigned)mask);
        return ICCOA_ERR_AGAIN;
    }

    int orc = iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
    if (orc != ICCOA_OK) {
        return orc;
    }

    /* Non-blocking castd stop (ignore NOT_FOUND if castd isn't running) */
    (void)iccoa_wifi_ap_stop_castd(ap);

    /* Ensure PF rules are active before streaming (bypass early-boot defer on real peer!) */
    int prc = wifi_pf_ensure_internal(ap, iccoa_monotonic_ms(), false);
    if (prc != ICCOA_OK && prc != ICCOA_ERR_UNSUPPORTED) {
        ICCOA_LOGW(TAG, "PF rule check returned %s (continuing without overwriting PF)",
                   iccoa_err_str(prc));
    }

    /* v2.0.7: Suppress bcm2 off-channel scanning (AP_SCAN 0 + SCAN_INTERVAL 300) */
    (void)iccoa_wifi_ap_set_bcm2_scan_suppress(ap, true);
    return ICCOA_OK;
}

void iccoa_wifi_ap_on_session_end(iccoa_wifi_ap_t *ap) {
    if (!ap) return;

    wifi_lock(&ap->lock);
    bool was_backed_off = ap->bcm2_scan_backed_off;
    wifi_unlock(&ap->lock);

    if (was_backed_off) {
        (void)iccoa_wifi_ap_set_bcm2_scan_suppress(ap, false);
    }
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA);
}

void iccoa_wifi_ap_get_stats(const iccoa_wifi_ap_t *ap, iccoa_wifi_ap_stats_t *out) {
    if (!ap || !out) return;
    iccoa_wifi_ap_t *mut = (iccoa_wifi_ap_t *)ap;
    wifi_lock(&mut->lock);
    *out = ap->stats;
    wifi_unlock(&mut->lock);
}
