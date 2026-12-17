/**
 * @file test_wifi_bus.c
 * @brief Host unit & loopback integration test suite for `iccoa_wifi_ap` and `iccoa_chan_bus`:
 *   1. `/tmp/ap.config.bcm0` hostapd parser (SSID/PSK/BSSID/5GHz channel->freq + hidden SSID warn)
 *   2. P2878 PF RAM incremental merger (preserves bcm2:2012/8080, 50421, ncm0, carplay0, tables,
 *      lo0, NAT; injects 57209/tcp & 15550/{tcp,udp} max-src-states 64 before block; strips queue())
 *   3. 30s PF keepalive re-injection after simulated `touareg_netd` wipe + `-nf` precheck failure guard
 *   4. Non-blocking HTTP `GET /stop` to `touareg_castd`
 *   5. Bidirectional symmetric interlocks (`/tmp/hicar_video_active`, real CarPlay vs sticky
 *      `carPlayYield` rejection, `/tmp/proj_owner.state` claim/conflict/TTL/release)
 *   6. Full `127.0.0.1` loopback `ICCOA_XPORT_WIFI_DIRECT` 7-channel data plane (zero 8B Mux/Ch1,
 *      late-bind connect retry, deferred RTSP/UIBC gate, normal post-AUTH close, non-fatal SENSOR
 *      close, RTP UDP->u16be->iccoa_mpegts_feed_rtp_tcp & RTP TCP, CONTROL disconnect cleanup)
 *   7. `ICCOA_XPORT_USB_AOA` 8B Mux passthrough + graceful 50ms flush mode switching
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <sys/utime.h>
typedef SOCKET t_sock_t;
#define T_INVALID_SOCK INVALID_SOCKET
#define T_CLOSE(s) do { if ((s) != INVALID_SOCKET) { closesocket(s); (s) = INVALID_SOCKET; } } while (0)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
typedef int t_sock_t;
#define T_INVALID_SOCK (-1)
#define T_CLOSE(s) do { if ((s) >= 0) { close(s); (s) = -1; } } while (0)
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iccoa_common.h"
#include "iccoa_mpegts.h"
#include "iccoa_usb_aoa.h"
#include "iccoa_wifi_ap.h"
#include "iccoa_chan_bus.h"

static int g_checks = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
    g_checks++; \
} while (0)

static void ensure_tmp_dir(void) {
#ifdef _WIN32
    (void)_mkdir("build");
    (void)_mkdir("build\\test_wifi_tmp");
#else
    (void)mkdir("build", 0755);
    (void)mkdir("build/test_wifi_tmp", 0755);
#endif
}

static void write_text(const char *path, const char *txt) {
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    size_t n = strlen(txt);
    if (n > 0u) CHECK(fwrite(txt, 1u, n, fp) == n);
    fclose(fp);
}

static size_t read_text(const char *path, char *buf, size_t cap) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (cap > 0u) buf[0] = '\0';
        return 0u;
    }
    size_t n = fread(buf, 1u, cap - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    return n;
}

static void rm_file(const char *path) {
    (void)remove(path);
}

static void set_age_sec(const char *path, int age_sec) {
    time_t t = time(NULL) - (time_t)age_sec;
#ifdef _WIN32
    struct _utimbuf ub;
    ub.actime  = t;
    ub.modtime = t;
    CHECK(_utime(path, &ub) == 0);
#else
    struct utimbuf ub;
    ub.actime  = t;
    ub.modtime = t;
    CHECK(utime(path, &ub) == 0);
#endif
}

static void t_set_nonblock(t_sock_t s) {
#ifdef _WIN32
    u_long nb = 1u;
    (void)ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

static t_sock_t t_listen_tcp(uint16_t req_port, uint16_t *out_port) {
    t_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(s != T_INVALID_SOCK);
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, (int)sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(req_port);
    CHECK(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
    CHECK(bind(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) == 0);
    CHECK(listen(s, 4) == 0);
    t_set_nonblock(s);
    if (out_port) {
        struct sockaddr_in bsa;
        memset(&bsa, 0, sizeof(bsa));
#ifdef _WIN32
        int len = (int)sizeof(bsa);
#else
        socklen_t len = (socklen_t)sizeof(bsa);
#endif
        CHECK(getsockname(s, (struct sockaddr *)&bsa, &len) == 0);
        *out_port = ntohs(bsa.sin_port);
    }
    return s;
}

static t_sock_t t_connect_tcp(uint16_t port) {
    t_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(s != T_INVALID_SOCK);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    CHECK(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
    CHECK(connect(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) == 0);
    return s;
}

static t_sock_t t_try_accept(t_sock_t lfd) {
    return accept(lfd, NULL, NULL);
}

static int t_send_all(t_sock_t s, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        int n = (int)send(s, (const char *)(buf + off), (int)(len - off), 0);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int t_recv_exact_ms(t_sock_t s, uint8_t *buf, size_t len, uint32_t timeout_ms) {
    size_t got = 0u;
    uint64_t end = iccoa_monotonic_ms() + timeout_ms;
    while (got < len && iccoa_monotonic_ms() < end) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        struct timeval tv;
        tv.tv_sec  = 0;
        tv.tv_usec = 20000;
        if (select((int)s + 1, &rfds, NULL, NULL, &tv) > 0) {
            int n = (int)recv(s, (char *)(buf + got), (int)(len - got), 0);
            if (n <= 0) return -1;
            got += (size_t)n;
        }
    }
    return (got == len) ? 0 : -1;
}

/* ============================================================================
 * Test 1: /tmp/ap.config.bcm0 Parsing, 5GHz Channel->Freq & Hidden SSID Warn
 * ============================================================================ */

static void test_ap_config_parser(void) {
    printf("[TEST 1] ap.config.bcm0 parsing, 5GHz channel->freq & hidden SSID detection...\n");

    CHECK(iccoa_wifi_channel_to_freq_mhz(36)  == 5180u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(40)  == 5200u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(48)  == 5240u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(149) == 5745u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(157) == 5785u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(165) == 5825u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(1)   == 2412u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(11)  == 2462u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(14)  == 2484u);
    CHECK(iccoa_wifi_channel_to_freq_mhz(0)   == 0u);
    CHECK(iccoa_wifi_is_5ghz_non_dfs(36)  == true);
    CHECK(iccoa_wifi_is_5ghz_non_dfs(149) == true);
    CHECK(iccoa_wifi_is_5ghz_non_dfs(52)  == false);

    const char *conf_path = "build/test_wifi_tmp/ap.config.bcm0";
    write_text(conf_path,
               "# P2878 hostapd bcm0 5GHz SoftAP\n"
               "interface=bcm0\n"
               "hw_mode=a\n"
               "channel=36\n"
               "ssid=VW Touareg 5G\n"
               "wpa_passphrase=TouaregPass2026\n"
               "bssid=10:98:C3:A7:07:AD\n"
               "ignore_broadcast_ssid=0\n");

    iccoa_wifi_ap_info_t info;
    CHECK(iccoa_wifi_ap_read_conf_file(conf_path, &info) == ICCOA_OK);
    CHECK(info.valid == true);
    CHECK(strcmp(info.iface, "bcm0") == 0);
    CHECK(strcmp(info.ssid, "VW Touareg 5G") == 0);
    CHECK(strcmp(info.psk, "TouaregPass2026") == 0);
    CHECK(info.channel == 36);
    CHECK(info.freq_mhz == 5180u);
    CHECK(info.ignore_broadcast_ssid == 0);
    CHECK(info.ssid_hidden == false);
    CHECK(info.has_bssid == true);
    CHECK(strcmp(info.bssid, "10:98:c3:a7:07:ad") == 0);
    CHECK(info.bssid_bytes[0] == 0x10u && info.bssid_bytes[5] == 0xADu);
    CHECK(strcmp(info.ip_addr, "10.174.189.1") == 0);
    CHECK(strcmp(info.subnet_cidr, "10.174.189.0/24") == 0);

    /* Hidden SSID + Ch149 test */
    const char *hidden_txt =
        "interface=bcm0\r\n"
        "hw_mode=a\r\n"
        "channel=149\r\n"
        "ssid=VW_Hidden_AP\r\n"
        "wpa_passphrase=87654321\r\n"
        "ignore_broadcast_ssid=1\r\n";
    CHECK(iccoa_wifi_ap_parse_conf_text(hidden_txt, &info) == ICCOA_OK);
    CHECK(info.channel == 149);
    CHECK(info.freq_mhz == 5745u);
    CHECK(info.ignore_broadcast_ssid == 1);
    CHECK(info.ssid_hidden == true);

    /* Short PSK rejected */
    CHECK(iccoa_wifi_ap_parse_conf_text("ssid=Short\nwpa_passphrase=1234\n", &info) == ICCOA_ERR_PROTO);
    CHECK(info.valid == false);

    /* 6-digit factory default passphrase accepted (Touareg MIB3 default 123456) */
    CHECK(iccoa_wifi_ap_parse_conf_text("ssid=Short\nwpa_passphrase=123456\n", &info) == ICCOA_OK);
    CHECK(info.valid == true);

    /* Missing file safely keeps default 10.174.189.1 */
    CHECK(iccoa_wifi_ap_read_conf_file("build/test_wifi_tmp/nonexistent_ap.conf", &info) == ICCOA_ERR_NOT_FOUND);
    CHECK(strcmp(info.ip_addr, "10.174.189.1") == 0);

    rm_file(conf_path);
}

/* ============================================================================
 * Test 2: PF RAM Incremental Merger & 30s Keepalive Mock
 * ============================================================================ */

typedef struct mock_pf_env {
    char live_r[16384];
    char live_n[2048];
    char etc_pf[4096];
    char last_applied[16384];
    bool force_read_r_fail;
    bool force_read_n_fail;
    bool force_nf_fail;
    int  altq_busy_fail_remaining;
    int  nf_calls;
    int  apply_calls;
} mock_pf_env_t;

static int mock_pf_read_r(void *user, char *out_buf, size_t cap) {
    mock_pf_env_t *e = (mock_pf_env_t *)user;
    if (e->force_read_r_fail) {
        out_buf[0] = '\0';
        return ICCOA_ERR_IO;
    }
    snprintf(out_buf, cap, "%s", e->live_r);
    return ICCOA_OK;
}

static int mock_pf_read_n(void *user, char *out_buf, size_t cap) {
    mock_pf_env_t *e = (mock_pf_env_t *)user;
    if (e->force_read_n_fail) {
        out_buf[0] = '\0';
        return ICCOA_ERR_IO;
    }
    snprintf(out_buf, cap, "%s", e->live_n);
    return ICCOA_OK;
}

static int mock_pf_read_etc(void *user, char *out_buf, size_t cap) {
    mock_pf_env_t *e = (mock_pf_env_t *)user;
    snprintf(out_buf, cap, "%s", e->etc_pf);
    return ICCOA_OK;
}

static int mock_pf_dry_run(void *user, const char *conf_path, const char *err_path) {
    mock_pf_env_t *e = (mock_pf_env_t *)user;
    e->nf_calls++;
    if (e->force_nf_fail) {
        write_text(err_path, "syntax error at line 1: simulated pfctl -nf failure\n");
        return ICCOA_ERR_PROTO;
    }
    char buf[16384];
    CHECK(read_text(conf_path, buf, sizeof(buf)) > 0u);
    /* Verify no queue() remains if ALTQ wasn't emitted */
    if (strstr(buf, "altq ") == NULL) {
        CHECK(strstr(buf, "queue(") == NULL);
    }
    return ICCOA_OK;
}

static int mock_pf_apply(void *user, const char *conf_path, const char *err_path) {
    mock_pf_env_t *e = (mock_pf_env_t *)user;
    e->apply_calls++;
    char buf[16384];
    CHECK(read_text(conf_path, buf, sizeof(buf)) > 0u);
    if (e->altq_busy_fail_remaining > 0 && strstr(buf, "altq ") != NULL) {
        e->altq_busy_fail_remaining--;
        write_text(err_path, "pfctl: DIOCADDALTQ: Resource busy\n");
        return ICCOA_ERR_IO;
    }
    snprintf(e->live_r, sizeof(e->live_r), "%s", buf);
    snprintf(e->last_applied, sizeof(e->last_applied), "%s", buf);
    return ICCOA_OK;
}

static void test_pf_merge_and_keepalive(void) {
    printf("[TEST 2] PF RAM incremental merger (bcm2/ncm0/50421/queue-strip) & 30s keepalive...\n");

    const char *etc_pf =
        "wla2_if = \"bcm0\"\n"
        "table <blacklist> persist\n"
        "table <multicast> persist { 224.0.0.0/4, FF00::/8 }\n"
        "set block-policy drop\n"
        "set skip on lo0\n"
        "altq on $wla2_if priq bandwidth 300Mb qlimit 400 queue { default_out, default_ack, med_out, med_ack }\n"
        "queue default_out qlimit 50 priority 2 priq(red, default)\n";

    const char *live_r =
        "scrub in all fragment reassemble\n"
        "pass quick on lo0 all\n"
        "pass out quick on bcm2 all keep state\n"
        "pass in quick on bcm2 inet proto tcp from any to (bcm2) port {2012, 8080} keep state\n"
        "block drop in quick on bcm0 from <blacklist>\n"
        "pass in quick on bcm0 inet proto tcp from any to (bcm0) port 50421:50423 keep state (max 50) queue(med_out, med_ack)\n"
        "pass in quick on bcm0 proto tcp from any to (bcm0) port 6030 keep state queue default_out\n"
        "block drop in quick on bcm0 from any to (bcm0)\n"
        "pass out quick on bcm0 all keep state queue(default_out, default_ack)\n"
        "pass in quick on ncm0 proto tcp from any to any port {7200:7202, 25010} keep state\n"
        "pass in quick on carplay0 proto tcp from any to any port { 5000:5001 } keep state\n"
        "block drop all\n";

    const char *live_n =
        "nat pass on ecm0 tagged WLAN -> (ecm0)\n"
        "rdr pass on en0 inet proto tcp from any to (en0) port 122 -> 10.0.0.16 port 22\n";

    CHECK(iccoa_wifi_pf_has_iccoa_rules(live_r, "bcm0", 57209u, 15550u) == false);

    /* Strip queue() unit check */
    char stripped[256];
    CHECK(iccoa_wifi_pf_strip_queue_clause(
              "pass out quick on bcm0 all keep state queue(default_out, default_ack)",
              stripped, sizeof(stripped)) == ICCOA_OK);
    CHECK(strcmp(stripped, "pass out quick on bcm0 all keep state") == 0);

    /* Pure merge with strip_queues=true */
    char merged[16384];
    CHECK(iccoa_wifi_pf_build_merged_conf(etc_pf, live_r, live_n,
                                          "bcm0", "10.174.189.0/24",
                                          57209u, 15550u, true /* strip_queues */,
                                          merged, sizeof(merged)) == ICCOA_OK);

    /* Verify exact QNX 6.6 / OpenBSD 4.x PF rules injected (inet + source-track rule + max-src-states 64) */
    const char *exp_auth = "pass in quick on bcm0 inet proto tcp from 10.174.189.0/24 to (bcm0) port 57209 keep state (max 128, source-track rule, max-src-nodes 8, max-src-states 64)";
    const char *exp_rtp  = "pass in quick on bcm0 inet proto {tcp, udp} from 10.174.189.0/24 to (bcm0) port 15550 keep state (max 128, source-track rule, max-src-nodes 8, max-src-states 64)";
    const char *p_auth   = strstr(merged, exp_auth);
    const char *p_rtp    = strstr(merged, exp_rtp);
    const char *p_blk_b0 = strstr(merged, "block drop in quick on bcm0 from any to (bcm0)");
    const char *p_blk_all= strstr(merged, "block drop all");
    CHECK(p_auth != NULL);
    CHECK(p_rtp  != NULL);
    CHECK(p_blk_b0 != NULL);
    CHECK(p_blk_all != NULL);
    CHECK(p_auth < p_blk_b0 && p_rtp < p_blk_b0);
    CHECK(p_auth < p_blk_all && p_rtp < p_blk_all);

    /* Verify catch-all block variants: block drop in all, block return all, and trailing queue/label on bcm0 */
    {
        char m_alt[4096];
        const char *alt_r1 = "pass quick on lo0 all\nblock drop in quick on bcm0 all queue(default_out, default_ack)\n";
        CHECK(iccoa_wifi_pf_build_merged_conf(NULL, alt_r1, NULL, "bcm0", "10.174.189.0/24",
                                              57209u, 15550u, true, m_alt, sizeof(m_alt)) == ICCOA_OK);
        CHECK(strstr(m_alt, exp_auth) != NULL);
        CHECK(strstr(m_alt, "block drop in quick on bcm0 all") != NULL);
        CHECK(strstr(m_alt, exp_auth) < strstr(m_alt, "block drop in quick on bcm0 all"));

        const char *alt_r2 = "pass quick on lo0 all\nblock drop in all\n";
        CHECK(iccoa_wifi_pf_build_merged_conf(NULL, alt_r2, NULL, "bcm0", "10.174.189.0/24",
                                              57209u, 15550u, true, m_alt, sizeof(m_alt)) == ICCOA_OK);
        CHECK(strstr(m_alt, exp_auth) != NULL && strstr(m_alt, "block drop in all") != NULL);
        CHECK(strstr(m_alt, exp_auth) < strstr(m_alt, "block drop in all"));

        const char *alt_r3 = "pass quick on lo0 all\nblock return all label \"deny\"\n";
        CHECK(iccoa_wifi_pf_build_merged_conf(NULL, alt_r3, NULL, "bcm0", "10.174.189.0/24",
                                              57209u, 15550u, true, m_alt, sizeof(m_alt)) == ICCOA_OK);
        CHECK(strstr(m_alt, exp_auth) != NULL && strstr(m_alt, "block return all label") != NULL);
        CHECK(strstr(m_alt, exp_auth) < strstr(m_alt, "block return all label"));
    }

    /* Verify ALL existing OEM & mod rules preserved + queue() stripped */
    CHECK(strstr(merged, "table <blacklist> persist") != NULL);
    CHECK(strstr(merged, "set skip on lo0") != NULL);
    CHECK(strstr(merged, "scrub in all fragment reassemble") != NULL);
    CHECK(strstr(merged, "nat pass on ecm0 tagged WLAN -> (ecm0)") != NULL);
    CHECK(strstr(merged, "port {2012, 8080}") != NULL);
    CHECK(strstr(merged, "port 50421:50423") != NULL);
    CHECK(strstr(merged, "on ncm0 proto tcp") != NULL);
    CHECK(strstr(merged, "on carplay0 proto tcp") != NULL);
    CHECK(strstr(merged, "queue(") == NULL);
    CHECK(strstr(merged, "queue default_out") == NULL);
    CHECK(strstr(merged, "altq ") == NULL);

    /* Verify pf_has_iccoa_rules works on BOTH raw merged conf AND expanded pfctl -sr format */
    CHECK(iccoa_wifi_pf_has_iccoa_rules(merged, "bcm0", 57209u, 15550u) == true);
    const char *expanded_sr =
        "pass in quick on bcm0 inet proto tcp from 10.174.189.0/24 to (bcm0) port = 57209 keep state (max-src-states 64)\n"
        "pass in quick on bcm0 inet proto tcp from 10.174.189.0/24 to (bcm0) port = 15550 keep state (max-src-states 64)\n"
        "pass in quick on bcm0 inet proto udp from 10.174.189.0/24 to (bcm0) port = 15550 keep state (max-src-states 64)\n";
    CHECK(iccoa_wifi_pf_has_iccoa_rules(expanded_sr, "bcm0", 57209u, 15550u) == true);

    /* Verify idempotency (second merge produces exact single copy of 57209/15550) */
    char merged2[16384];
    CHECK(iccoa_wifi_pf_build_merged_conf(etc_pf, merged, live_n,
                                          "bcm0", "10.174.189.0/24",
                                          57209u, 15550u, true,
                                          merged2, sizeof(merged2)) == ICCOA_OK);
    const char *first_57209 = strstr(merged2, "port 57209");
    CHECK(first_57209 != NULL);
    CHECK(strstr(first_57209 + 10, "port 57209") == NULL);

    /* Test stateful 30s keepalive + simulated touareg_netd wipe + -nf failure safety */
    mock_pf_env_t env;
    memset(&env, 0, sizeof(env));
    snprintf(env.live_r, sizeof(env.live_r), "%s", live_r);
    snprintf(env.live_n, sizeof(env.live_n), "%s", live_n);
    snprintf(env.etc_pf, sizeof(env.etc_pf), "%s", "set skip on lo0\n"); /* no altq -> direct strip pass */

    iccoa_wifi_pf_ops_t pf_ops;
    pf_ops.read_live_rules = mock_pf_read_r;
    pf_ops.read_live_nat   = mock_pf_read_n;
    pf_ops.read_etc_pf     = mock_pf_read_etc;
    pf_ops.dry_run_file    = mock_pf_dry_run;
    pf_ops.apply_file      = mock_pf_apply;
    pf_ops.user            = &env;

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.pf_tmp_path     = "build/test_wifi_tmp/iccoa_pf.conf";
    cfg.pf_err_path     = "build/test_wifi_tmp/iccoa_pf_err.txt";
    cfg.pf_fail_path    = "build/test_wifi_tmp/iccoa_pf_fail.conf";
    cfg.pf_keepalive_ms = 30000u;
    cfg.pf_ops          = &pf_ops;

    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    /* First keepalive applies missing rules */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 1000u) == ICCOA_OK);
    CHECK(env.nf_calls == 1 && env.apply_calls == 1);
    CHECK(iccoa_wifi_pf_has_iccoa_rules(env.live_r, "bcm0", 57209u, 15550u) == true);

    /* Too soon (<30s): skipped */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 15000u) == ICCOA_OK);
    CHECK(env.apply_calls == 1);

    /* Simulate touareg_netd reloading PF and wiping 57209/15550 */
    snprintf(env.live_r, sizeof(env.live_r), "%s", live_r);
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 32000u) == ICCOA_OK);
    CHECK(env.apply_calls == 2);
    CHECK(iccoa_wifi_pf_has_iccoa_rules(env.live_r, "bcm0", 57209u, 15550u) == true);

    /* Simulate pfctl -nf failure -> MUST NOT call apply_file, MUST keep pf_err_path! */
    snprintf(env.live_r, sizeof(env.live_r), "%s", live_r);
    env.force_nf_fail = true;
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 65000u) != ICCOA_OK);
    CHECK(env.apply_calls == 2); /* unchanged! */
    char err_txt[256];
    CHECK(read_text(cfg.pf_err_path, err_txt, sizeof(err_txt)) > 0u);
    CHECK(strstr(err_txt, "simulated pfctl -nf failure") != NULL);

    iccoa_wifi_ap_stats_t st;
    iccoa_wifi_ap_get_stats(ap, &st);
    CHECK(st.pf_reloads_ok == 2u && st.pf_reloads_fail == 1u);

    iccoa_wifi_ap_destroy(ap);
    rm_file(cfg.pf_tmp_path);
    rm_file(cfg.pf_err_path);
    rm_file(cfg.pf_fail_path);
}

/* ============================================================================
 * Test 3: Non-Blocking HTTP GET /stop to touareg_castd
 * ============================================================================ */

static void test_castd_stop_nonblocking(void) {
    printf("[TEST 3] Non-blocking HTTP GET /stop to touareg_castd...\n");

    uint16_t castd_port = 0u;
    t_sock_t srv = t_listen_tcp(0u, &castd_port);

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.castd_host = "127.0.0.1";
    cfg.castd_port = castd_port;

    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    CHECK(iccoa_wifi_ap_stop_castd(ap) == ICCOA_OK);

    t_sock_t cli = T_INVALID_SOCK;
    for (int i = 0; i < 20 && cli == T_INVALID_SOCK; i++) {
        cli = t_try_accept(srv);
        if (cli == T_INVALID_SOCK) iccoa_sleep_ms(5u);
    }
    CHECK(cli != T_INVALID_SOCK);

    uint8_t req[128];
    memset(req, 0, sizeof(req));
    CHECK(t_recv_exact_ms(cli, req, 18u, 500u) == 0);
    CHECK(strncmp((const char *)req, "GET /stop HTTP/1.1", 18u) == 0);

    T_CLOSE(cli);
    T_CLOSE(srv);

    /* Closed port degrades quickly without hanging */
    uint64_t t0 = iccoa_monotonic_ms();
    int rc = iccoa_wifi_ap_stop_castd(ap);
    uint64_t dt = iccoa_monotonic_ms() - t0;
    CHECK(rc != ICCOA_OK);
    CHECK(dt < 1500u);

    iccoa_wifi_ap_destroy(ap);
}

/* ============================================================================
 * Test 4: Bidirectional Symmetric Interlocks (HiCar, Real CarPlay, proj_owner)
 * ============================================================================ */

static void test_symmetric_interlocks(void) {
    printf("[TEST 4] Bidirectional interlocks (/tmp/hicar_video_active, CarPlay, proj_owner)...\n");

    const char *p_hicar   = "build/test_wifi_tmp/hicar_video_active";
    const char *p_cp_flag = "build/test_wifi_tmp/carplay_active";
    const char *p_cl      = "build/test_wifi_tmp/cl_status";
    const char *p_bridge  = "build/test_wifi_tmp/touch_probe.state";
    const char *p_owner   = "build/test_wifi_tmp/proj_owner.state";
    rm_file(p_hicar); rm_file(p_cp_flag); rm_file(p_cl); rm_file(p_bridge); rm_file(p_owner);

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.hicar_active_path   = p_hicar;
    cfg.carplay_active_path = p_cp_flag;
    cfg.cl_status_path      = p_cl;
    cfg.bridge_state_path   = p_bridge;
    cfg.proj_owner_path     = p_owner;

    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    uint32_t mask = 0u;
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false);
    CHECK(mask == ICCOA_INTERLOCK_NONE);
    CHECK(iccoa_wifi_ap_should_pause_ble_adv(ap) == false);

    /* 4a. Fresh /tmp/hicar_video_active -> ICCOA MUST yield & pause BLE adv & reject claim */
    write_text(p_hicar, "1700000000\n");
    CHECK(iccoa_wifi_ap_is_hicar_active(ap) == true);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == true);
    CHECK((mask & ICCOA_INTERLOCK_HICAR) != 0u);
    CHECK(iccoa_wifi_ap_should_pause_ble_adv(ap) == true);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA) == ICCOA_ERR_AGAIN);

    /* Stale hicar_video_active (>6s) -> clears automatically */
    set_age_sec(p_hicar, 15);
    CHECK(iccoa_wifi_ap_is_hicar_active(ap) == false);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false);

    /* Explicit "0" in hicar_video_active -> inactive */
    write_text(p_hicar, "0\n");
    CHECK(iccoa_wifi_ap_is_hicar_active(ap) == false);
    rm_file(p_hicar);

    /* 4b. Sticky carPlayYield=true MUST NEVER false-trigger CarPlay yield! */
    write_text(p_bridge,
               "carPlayYield=true\n"
               "activeEntConn=162\n"
               "real_carplay_busy=false\n"
               "native59=none\n"
               "current_view=Cm_Main\n");
    CHECK(iccoa_wifi_ap_is_carplay_active(ap) == false);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false);

    /* Real CarPlay signals: cl_status rx=1, carplay_active flag, Cm_0409 view */
    write_text(p_cl, "cp=1 rx=1 fps=30\n");
    CHECK(iccoa_wifi_ap_is_carplay_active(ap) == true);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == true);
    CHECK((mask & ICCOA_INTERLOCK_CARPLAY) != 0u);
    CHECK(iccoa_wifi_ap_should_pause_ble_adv(ap) == true);
    rm_file(p_cl);

    write_text(p_cp_flag, "1\n");
    CHECK(iccoa_wifi_ap_is_carplay_active(ap) == true);
    rm_file(p_cp_flag);

    write_text(p_bridge, "real_carplay_busy=false\ncurrent_view=Cm_0409\n");
    CHECK(iccoa_wifi_ap_is_carplay_active(ap) == true);
    rm_file(p_bridge);
    CHECK(iccoa_wifi_ap_is_carplay_active(ap) == false);

    /* 4c. /tmp/proj_owner.state claim, iccoa_usb/iccoa_wifi prefix, conflict protection & release */
    CHECK(iccoa_wifi_owner_is_iccoa(ICCOA_WIFI_OWNER_ICCOA) == true);
    CHECK(iccoa_wifi_owner_is_iccoa(ICCOA_WIFI_OWNER_ICCOA_USB) == true);
    CHECK(iccoa_wifi_owner_is_iccoa(ICCOA_WIFI_OWNER_ICCOA_WIFI) == true);
    CHECK(iccoa_wifi_owner_is_iccoa(ICCOA_WIFI_OWNER_HICAR) == false);
    CHECK(iccoa_wifi_owner_is_iccoa(ICCOA_WIFI_OWNER_CARPLAY) == false);
    CHECK(iccoa_wifi_owner_is_iccoa("iccoax") == false);
    CHECK(iccoa_wifi_owner_is_iccoa(NULL) == false);

    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA) == ICCOA_OK);
    iccoa_proj_owner_t ow;
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK);
    CHECK(ow.present && ow.fresh && strcmp(ow.owner, "iccoa") == 0);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false); /* Own lock never blocks self */

    /* Intra-ICCOA switch: iccoa -> iccoa_wifi -> iccoa_usb MUST succeed with zero self-lock! */
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, "iccoa_wifi") == 0);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false);
    CHECK(iccoa_wifi_ap_should_pause_ble_adv(ap) == false);

    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, "iccoa_usb") == 0);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == false);

    /* Releasing specific "iccoa_wifi" does NOT delete "iccoa_usb", while wildcard "iccoa" DOES */
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, "iccoa_usb") == 0);
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_ERR_NOT_FOUND);

    /* on_session_end() releases iccoa_wifi cleanly */
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI) == ICCOA_OK);
    iccoa_wifi_ap_on_session_end(ap);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_ERR_NOT_FOUND);

    /* HiCar active blocks iccoa_usb AND iccoa_wifi claims too */
    write_text(p_hicar, "1700000001\n");
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_ERR_AGAIN);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI) == ICCOA_ERR_AGAIN);
    rm_file(p_hicar);

    /* Another owner holds proj_owner.state -> blocks ICCOA and cannot be deleted by ICCOA */
    char hicar_ow[128];
    snprintf(hicar_ow, sizeof(hicar_ow), "owner=hicar pid=4321 ts=%lld\n", (long long)time(NULL));
    write_text(p_owner, hicar_ow);
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == true);
    CHECK((mask & ICCOA_INTERLOCK_OWNER_OTHER) != 0u);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA) == ICCOA_ERR_AGAIN);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_ERR_AGAIN);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_WIFI) == ICCOA_ERR_AGAIN);
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA); /* MUST NOT delete hicar's file */
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, "hicar") == 0);

    /* Expired other owner -> ICCOA reclaims & releases cleanly */
    set_age_sec(p_owner, 12);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK);
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_ERR_NOT_FOUND);

    iccoa_wifi_ap_destroy(ap);
    rm_file(p_hicar); rm_file(p_cp_flag); rm_file(p_cl); rm_file(p_bridge); rm_file(p_owner);
}

/* ============================================================================
 * Test 5: Full 127.0.0.1 Loopback WIFI_DIRECT 7-Channel Data Plane
 * ============================================================================ */

typedef struct loopback_sink {
    char     peer_ip[64];
    int      peer_cb_cnt;
    int      open_cnt[10];
    int      deferred_cnt;
    int      close_cnt[10];
    int      disconnect_cnt;
    int      last_disconnect_err;

    uint8_t  auth_rx[128];   size_t auth_rx_len;
    uint8_t  ctrl_rx[128];   size_t ctrl_rx_len;
    uint8_t  media_rx[128];  size_t media_rx_len;
    uint8_t  sensor_rx[128]; size_t sensor_rx_len;
    uint8_t  rtsp_rx[256];   size_t rtsp_rx_len;
    uint8_t  rtp_rx[2048];   size_t rtp_rx_len;
    int      rtp_udp_raw_cnt;
    size_t   rtp_udp_raw_last_len;

    iccoa_mpegts_t mpegts;
    bool           feed_mpegts;
} loopback_sink_t;

static int port_slot(int32_t port) {
    switch (port) {
        case ICCOA_PORT_AUTH:    return 0;
        case ICCOA_PORT_CONTROL: return 1;
        case ICCOA_PORT_MEDIA:   return 2;
        case ICCOA_PORT_SENSOR:  return 3;
        case ICCOA_PORT_RTSP:    return 4;
        case ICCOA_PORT_UIBC:    return 5;
        case ICCOA_PORT_RTP:     return 6;
        default:                 return 9;
    }
}

static void lb_on_peer(void *u, const char *ip) {
    loopback_sink_t *s = (loopback_sink_t *)u;
    snprintf(s->peer_ip, sizeof(s->peer_ip), "%s", ip);
    s->peer_cb_cnt++;
}

static void lb_on_open(void *u, int32_t port, uint32_t ch, uint8_t mt) {
    (void)ch; (void)mt;
    loopback_sink_t *s = (loopback_sink_t *)u;
    s->open_cnt[port_slot(port)]++;
}

static void lb_on_deferred(void *u, int32_t port, uint8_t mt) {
    (void)port; (void)mt;
    loopback_sink_t *s = (loopback_sink_t *)u;
    s->deferred_cnt++;
}

static void lb_on_close(void *u, int32_t port, uint32_t ch) {
    (void)ch;
    loopback_sink_t *s = (loopback_sink_t *)u;
    s->close_cnt[port_slot(port)]++;
}

static void lb_on_rtp_udp(void *u, const uint8_t *pkt, size_t len) {
    (void)pkt;
    loopback_sink_t *s = (loopback_sink_t *)u;
    s->rtp_udp_raw_cnt++;
    s->rtp_udp_raw_last_len = len;
}

static void lb_on_data(void *u, int32_t port, uint32_t ch, const uint8_t *data, size_t len) {
    (void)ch;
    loopback_sink_t *s = (loopback_sink_t *)u;
    switch (port) {
        case ICCOA_PORT_AUTH:
            if (s->auth_rx_len + len <= sizeof(s->auth_rx)) {
                memcpy(s->auth_rx + s->auth_rx_len, data, len);
                s->auth_rx_len += len;
            }
            break;
        case ICCOA_PORT_CONTROL:
            if (s->ctrl_rx_len + len <= sizeof(s->ctrl_rx)) {
                memcpy(s->ctrl_rx + s->ctrl_rx_len, data, len);
                s->ctrl_rx_len += len;
            }
            break;
        case ICCOA_PORT_MEDIA:
            if (s->media_rx_len + len <= sizeof(s->media_rx)) {
                memcpy(s->media_rx + s->media_rx_len, data, len);
                s->media_rx_len += len;
            }
            break;
        case ICCOA_PORT_SENSOR:
            if (s->sensor_rx_len + len <= sizeof(s->sensor_rx)) {
                memcpy(s->sensor_rx + s->sensor_rx_len, data, len);
                s->sensor_rx_len += len;
            }
            break;
        case ICCOA_PORT_RTSP:
            if (s->rtsp_rx_len + len <= sizeof(s->rtsp_rx)) {
                memcpy(s->rtsp_rx + s->rtsp_rx_len, data, len);
                s->rtsp_rx_len += len;
            }
            break;
        case ICCOA_PORT_RTP:
            if (s->rtp_rx_len + len <= sizeof(s->rtp_rx)) {
                memcpy(s->rtp_rx + s->rtp_rx_len, data, len);
                s->rtp_rx_len += len;
            }
            if (s->feed_mpegts) {
                (void)iccoa_mpegts_feed_rtp_tcp(&s->mpegts, data, len, iccoa_monotonic_ms());
            }
            break;
        default:
            break;
    }
}

static void lb_on_disconnect(void *u, int err) {
    loopback_sink_t *s = (loopback_sink_t *)u;
    s->disconnect_cnt++;
    s->last_disconnect_err = err;
}

static void test_wifi_direct_full_loopback(void) {
    printf("[TEST 5] Full 127.0.0.1 WIFI_DIRECT 7-channel loopback (zero 8B Mux, retry, RTP UDP+TCP)...\n");

    /* Bind mock phone servers for MEDIA, SENSOR, RTSP, UIBC now; reserve a port for CONTROL
     * and close it temporarily to test late-bind connect retry! */
    uint16_t p_ctrl = 0u, p_media = 0u, p_sensor = 0u, p_rtsp = 0u, p_uibc = 0u;
    t_sock_t tmp_ctrl = t_listen_tcp(0u, &p_ctrl);
    T_CLOSE(tmp_ctrl); /* Deliberately unbound at first -> forces retry! */

    t_sock_t srv_media  = t_listen_tcp(0u, &p_media);
    t_sock_t srv_sensor = t_listen_tcp(0u, &p_sensor);
    t_sock_t srv_rtsp   = t_listen_tcp(0u, &p_rtsp);
    t_sock_t srv_uibc   = t_listen_tcp(0u, &p_uibc);

    loopback_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    iccoa_mpegts_config_t ts_cfg;
    memset(&ts_cfg, 0, sizeof(ts_cfg));
    CHECK(iccoa_mpegts_init(&sink.mpegts, &ts_cfg) == ICCOA_OK);
    sink.feed_mpegts = true;

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                    = "127.0.0.1";
    wcfg.ephemeral_server_ports     = true;
    wcfg.auth_port                  = 0u;
    wcfg.rtp_udp_port               = 0u;
    wcfg.rtp_tcp_port               = 0u;
    wcfg.control_port               = p_ctrl;
    wcfg.media_port                 = p_media;
    wcfg.sensor_port                = p_sensor;
    wcfg.rtsp_port                  = p_rtsp;
    wcfg.uibc_port                  = p_uibc;
    wcfg.connect_attempt_timeout_ms = 200u;
    wcfg.connect_retry_interval_ms  = 40u;
    wcfg.connect_max_retries        = 40u;

    iccoa_chan_bus_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_channel_open     = lb_on_open;
    cbs.on_channel_deferred = lb_on_deferred;
    cbs.on_channel_close    = lb_on_close;
    cbs.on_channel_data     = lb_on_data;
    cbs.on_disconnect       = lb_on_disconnect;
    cbs.on_peer_connected   = lb_on_peer;
    cbs.on_rtp_udp_packet   = lb_on_rtp_udp;
    cbs.user                = &sink;

    iccoa_chan_bus_t *bus = iccoa_chan_bus_create_wifi(&wcfg, &cbs, 12000u);
    CHECK(bus != NULL);
    CHECK(iccoa_chan_bus_get_mode(bus) == ICCOA_XPORT_WIFI_DIRECT);

    uint16_t bound_auth    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t bound_rtp_udp = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);
    uint16_t bound_rtp_tcp = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, false);
    CHECK(bound_auth > 0u && bound_rtp_udp > 0u && bound_rtp_tcp > 0u);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_RTP) == true);

    /* 1. Mock phone connects to Car AUTH TCP server */
    t_sock_t ph_auth = t_connect_tcp(bound_auth);
    for (int i = 0; i < 20 && sink.open_cnt[port_slot(ICCOA_PORT_AUTH)] == 0; i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(sink.peer_cb_cnt == 1);
    CHECK(strcmp(sink.peer_ip, "127.0.0.1") == 0);
    CHECK(sink.open_cnt[port_slot(ICCOA_PORT_AUTH)] == 1);

    /* 2. Raw AUTH exchange (ZERO 8B Mux header!) */
    const uint8_t auth_req[] = "RAW_AUTH_REQ_NO_MUX";
    CHECK(t_send_all(ph_auth, auth_req, sizeof(auth_req) - 1u) == 0);
    for (int i = 0; i < 20 && sink.auth_rx_len < sizeof(auth_req) - 1u; i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(sink.auth_rx_len == sizeof(auth_req) - 1u);
    CHECK(memcmp(sink.auth_rx, auth_req, sizeof(auth_req) - 1u) == 0);

    const uint8_t auth_rsp[] = "RAW_AUTH_RSP_OK";
    CHECK(iccoa_chan_bus_send_port(bus, ICCOA_PORT_AUTH, auth_rsp, sizeof(auth_rsp) - 1u) == ICCOA_OK);
    uint8_t got_auth_rsp[32];
    CHECK(t_recv_exact_ms(ph_auth, got_auth_rsp, sizeof(auth_rsp) - 1u, 500u) == 0);
    CHECK(memcmp(got_auth_rsp, auth_rsp, sizeof(auth_rsp) - 1u) == 0);

    /* 3. AuthConfirm -> set_peer_ip("127.0.0.1:0") + set_auth_confirmed(true)
     *    CONTROL fails first attempt (not bound yet!), MEDIA & SENSOR connect, RTSP/UIBC deferred! */
    CHECK(iccoa_chan_bus_set_peer_ip(bus, "127.0.0.1:0") == ICCOA_OK);
    iccoa_chan_bus_set_auth_confirmed(bus, true);
    CHECK(iccoa_chan_bus_is_port_deferred(bus, ICCOA_PORT_RTSP) == true);
    CHECK(iccoa_chan_bus_is_port_deferred(bus, ICCOA_PORT_UIBC) == true);
    CHECK(sink.deferred_cnt == 2);

    /* Normal post-AuthConfirm close of AUTH socket MUST NOT disconnect session! */
    T_CLOSE(ph_auth);
    for (int i = 0; i < 5; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.close_cnt[port_slot(ICCOA_PORT_AUTH)] == 1);
    CHECK(sink.disconnect_cnt == 0);

    /* Late bind CONTROL server AFTER initial retry backoff -> bus MUST connect via retry! */
    t_sock_t srv_ctrl = t_listen_tcp(p_ctrl, NULL);
    t_sock_t ph_ctrl = T_INVALID_SOCK, ph_media = T_INVALID_SOCK, ph_sensor = T_INVALID_SOCK;
    for (int i = 0; i < 80 &&
         (sink.open_cnt[port_slot(ICCOA_PORT_CONTROL)] == 0 ||
          sink.open_cnt[port_slot(ICCOA_PORT_MEDIA)] == 0 ||
          sink.open_cnt[port_slot(ICCOA_PORT_SENSOR)] == 0 ||
          ph_ctrl == T_INVALID_SOCK ||
          ph_media == T_INVALID_SOCK ||
          ph_sensor == T_INVALID_SOCK); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 25u) >= 0);
        if (ph_ctrl   == T_INVALID_SOCK) ph_ctrl   = t_try_accept(srv_ctrl);
        if (ph_media  == T_INVALID_SOCK) ph_media  = t_try_accept(srv_media);
        if (ph_sensor == T_INVALID_SOCK) ph_sensor = t_try_accept(srv_sensor);
    }
    CHECK(ph_ctrl != T_INVALID_SOCK && ph_media != T_INVALID_SOCK && ph_sensor != T_INVALID_SOCK);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_CONTROL) == true);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_MEDIA) == true);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_SENSOR) == true);

    /* 4. CONTROL, MEDIA, SENSOR bidirectional traffic */
    const uint8_t ctrl_dn[] = "CTRL_FROM_PHONE";
    const uint8_t ctrl_up[] = "CTRL_FROM_CAR";
    CHECK(t_send_all(ph_ctrl, ctrl_dn, sizeof(ctrl_dn) - 1u) == 0);
    CHECK(iccoa_chan_bus_send_port(bus, ICCOA_PORT_CONTROL, ctrl_up, sizeof(ctrl_up) - 1u) == ICCOA_OK);
    uint8_t tmp[64];
    CHECK(t_recv_exact_ms(ph_ctrl, tmp, sizeof(ctrl_up) - 1u, 500u) == 0);
    CHECK(memcmp(tmp, ctrl_up, sizeof(ctrl_up) - 1u) == 0);

    const uint8_t media_dn[] = "NAV_TTS_AUDIO";
    CHECK(t_send_all(ph_media, media_dn, sizeof(media_dn) - 1u) == 0);
    const uint8_t sensor_up[] = "GEAR_D_60KMH";
    CHECK(iccoa_chan_bus_send_port(bus, ICCOA_PORT_SENSOR, sensor_up, sizeof(sensor_up) - 1u) == ICCOA_OK);
    CHECK(t_recv_exact_ms(ph_sensor, tmp, sizeof(sensor_up) - 1u, 500u) == 0);
    CHECK(memcmp(tmp, sensor_up, sizeof(sensor_up) - 1u) == 0);

    for (int i = 0; i < 20 && (sink.ctrl_rx_len == 0u || sink.media_rx_len == 0u); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(memcmp(sink.ctrl_rx, ctrl_dn, sizeof(ctrl_dn) - 1u) == 0);
    CHECK(memcmp(sink.media_rx, media_dn, sizeof(media_dn) - 1u) == 0);

    /* Phone closes SENSOR (S26U LF6/b behavior) -> non-fatal! */
    T_CLOSE(ph_sensor);
    for (int i = 0; i < 10 && sink.close_cnt[port_slot(ICCOA_PORT_SENSOR)] == 0; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.close_cnt[port_slot(ICCOA_PORT_SENSOR)] == 1);
    CHECK(sink.disconnect_cnt == 0);

    /* 5. Open deferred gate -> RTSP (7236) & UIBC (4321) actively connect! */
    iccoa_chan_bus_set_control_ready(bus, true);
    CHECK(iccoa_chan_bus_activate_all_deferred(bus) == 2);
    t_sock_t ph_rtsp = T_INVALID_SOCK, ph_uibc = T_INVALID_SOCK;
    for (int i = 0; i < 60 &&
         (sink.open_cnt[port_slot(ICCOA_PORT_RTSP)] == 0 ||
          sink.open_cnt[port_slot(ICCOA_PORT_UIBC)] == 0 ||
          ph_rtsp == T_INVALID_SOCK ||
          ph_uibc == T_INVALID_SOCK); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
        if (ph_rtsp == T_INVALID_SOCK) ph_rtsp = t_try_accept(srv_rtsp);
        if (ph_uibc == T_INVALID_SOCK) ph_uibc = t_try_accept(srv_uibc);
    }
    CHECK(ph_rtsp != T_INVALID_SOCK && ph_uibc != T_INVALID_SOCK);

    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    CHECK(t_send_all(ph_rtsp, (const uint8_t *)m1, strlen(m1)) == 0);
    const char *touch_json = "{\"type\":1,\"action\":0,\"x0\":500,\"y0\":300}";
    CHECK(iccoa_chan_bus_send_port(bus, ICCOA_PORT_UIBC, (const uint8_t *)touch_json, strlen(touch_json)) == ICCOA_OK);
    CHECK(t_recv_exact_ms(ph_uibc, tmp, strlen(touch_json), 500u) == 0);
    CHECK(memcmp(tmp, touch_json, strlen(touch_json)) == 0);
    for (int i = 0; i < 20 && sink.rtsp_rx_len < strlen(m1); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(memcmp(sink.rtsp_rx, m1, strlen(m1)) == 0);

    /* 6. RTP UDP 15550 -> auto u16be frame -> lossless iccoa_mpegts_feed_rtp_tcp()! */
    uint8_t rtp_pkt[12u + 188u];
    memset(rtp_pkt, 0, sizeof(rtp_pkt));
    rtp_pkt[0]  = 0x80u; /* V=2 */
    rtp_pkt[1]  = 0x21u; /* PT=33 (MP2T) */
    rtp_pkt[3]  = 1u;    /* seq=1 */
    rtp_pkt[12] = 0x47u; /* MPEG-TS sync byte */
    rtp_pkt[13] = 0x10u; /* PID 0x1011 (fallback video) */
    rtp_pkt[14] = 0x11u;
    rtp_pkt[15] = 0x10u; /* payload only */

    t_sock_t udp_tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(udp_tx != T_INVALID_SOCK);
    struct sockaddr_in dst_udp;
    memset(&dst_udp, 0, sizeof(dst_udp));
    dst_udp.sin_family = AF_INET;
    dst_udp.sin_port   = htons(bound_rtp_udp);
    CHECK(inet_pton(AF_INET, "127.0.0.1", &dst_udp.sin_addr) == 1);
    CHECK(sendto(udp_tx, (const char *)rtp_pkt, (int)sizeof(rtp_pkt), 0,
                 (const struct sockaddr *)&dst_udp, (int)sizeof(dst_udp)) == (int)sizeof(rtp_pkt));
    T_CLOSE(udp_tx);

    for (int i = 0; i < 20 && sink.rtp_udp_raw_cnt == 0; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.rtp_udp_raw_cnt == 1);
    CHECK(sink.rtp_udp_raw_last_len == sizeof(rtp_pkt));
    CHECK(sink.rtp_rx_len == 2u + sizeof(rtp_pkt));
    CHECK(iccoa_rd_be16(sink.rtp_rx) == (uint16_t)sizeof(rtp_pkt));
    iccoa_mpegts_stats_t ts_st;
    iccoa_mpegts_get_stats(&sink.mpegts, &ts_st);
    CHECK(ts_st.rtp_packets == 1u && ts_st.ts_packets == 1u);

    /* 7. RTP TCP 15550 -> direct pass-through into iccoa_mpegts_feed_rtp_tcp()! */
    t_sock_t ph_rtp_tcp = t_connect_tcp(bound_rtp_tcp);
    uint8_t tcp_rtp[2u + sizeof(rtp_pkt)];
    iccoa_wr_be16(tcp_rtp, (uint16_t)sizeof(rtp_pkt));
    rtp_pkt[3] = 2u; /* seq=2 */
    memcpy(tcp_rtp + 2u, rtp_pkt, sizeof(rtp_pkt));
    CHECK(t_send_all(ph_rtp_tcp, tcp_rtp, sizeof(tcp_rtp)) == 0);
    for (int i = 0; i < 20; i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
        iccoa_mpegts_get_stats(&sink.mpegts, &ts_st);
        if (ts_st.rtp_packets >= 2u) break;
    }
    CHECK(ts_st.rtp_packets == 2u && ts_st.ts_packets == 2u);
    T_CLOSE(ph_rtp_tcp);

    /* 8. CONTROL peer disconnect -> tears down session cleanly */
    T_CLOSE(ph_ctrl);
    int drc = 0;
    for (int i = 0; i < 20 && sink.disconnect_cnt == 0; i++) {
        drc = iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(drc < 0 && sink.disconnect_cnt == 1);

    /* Reset closes remaining client sockets while preserving bound AUTH & RTP listeners */
    iccoa_chan_bus_reset(bus);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_CONTROL) == false);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_RTSP) == false);
    CHECK(iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false) == bound_auth);

    iccoa_chan_bus_stats_t bst;
    iccoa_chan_bus_get_stats(bus, &bst);
    CHECK(bst.rtp_udp_packets_rx == 1u && bst.rtp_tcp_chunks_rx >= 1u);
    CHECK(bst.connect_retries >= 1u); /* Proves late-bind retry fired! */

    iccoa_chan_bus_destroy(bus);
    T_CLOSE(ph_media); T_CLOSE(ph_rtsp); T_CLOSE(ph_uibc);
    T_CLOSE(srv_ctrl); T_CLOSE(srv_media); T_CLOSE(srv_sensor); T_CLOSE(srv_rtsp); T_CLOSE(srv_uibc);
}

/* ============================================================================
 * Test 6: USB_AOA 8B Mux Passthrough & Graceful 50ms Flush Mode Switching
 * ============================================================================ */

typedef struct mem_pipe {
    uint8_t rx[4096];
    size_t  rx_pos;
    size_t  rx_len;
    uint8_t tx[4096];
    size_t  tx_len;
    bool    connected;
} mem_pipe_t;

static int mp_read(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mem_pipe_t *p = (mem_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_USB_UNPLUGGED;
    if (p->rx_pos >= p->rx_len) return 0;
    size_t n = ICCOA_MIN(max_len, p->rx_len - p->rx_pos);
    memcpy(buf, p->rx + p->rx_pos, n);
    p->rx_pos += n;
    return (int)n;
}

static int mp_write(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mem_pipe_t *p = (mem_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_USB_UNPLUGGED;
    if (p->tx_len + len > sizeof(p->tx)) return ICCOA_ERR_OVERFLOW;
    memcpy(p->tx + p->tx_len, data, len);
    p->tx_len += len;
    return ICCOA_OK;
}

static bool mp_is_conn(void *impl) {
    return ((mem_pipe_t *)impl)->connected;
}

static const iccoa_transport_ops_t k_mem_pipe_ops = {
    mp_read, mp_write, NULL, mp_is_conn, NULL
};

static void mp_push_mux_frame(mem_pipe_t *p, uint32_t ch, const uint8_t *payload, size_t len) {
    uint8_t hdr[8];
    iccoa_wr_be32(hdr + 0u, ch);
    iccoa_wr_be32(hdr + 4u, (uint32_t)len);
    memcpy(p->rx + p->rx_len, hdr, 8u);
    p->rx_len += 8u;
    size_t wire = (len < 8u) ? 8u : len;
    memset(p->rx + p->rx_len, 0, wire);
    if (len > 0u) memcpy(p->rx + p->rx_len, payload, len);
    p->rx_len += wire;
}

typedef struct sw_tracker {
    int calls;
    iccoa_xport_mode_t last_old;
    iccoa_xport_mode_t last_new;
} sw_tracker_t;

static void on_pre_switch(void *u, iccoa_xport_mode_t old_m, iccoa_xport_mode_t new_m) {
    sw_tracker_t *t = (sw_tracker_t *)u;
    t->calls++;
    t->last_old = old_m;
    t->last_new = new_m;
}

static void test_usb_passthrough_and_mode_switch(void) {
    printf("[TEST 6] USB_AOA 8B Mux passthrough & 50ms flush wired<->wireless switching...\n");

    /* Policy truth table */
    CHECK(iccoa_chan_bus_select_preferred_mode(true,  true,  true)  == ICCOA_XPORT_NONE);
    CHECK(iccoa_chan_bus_select_preferred_mode(true,  true,  false) == ICCOA_XPORT_USB_AOA);
    CHECK(iccoa_chan_bus_select_preferred_mode(false, true,  false) == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_chan_bus_select_preferred_mode(false, false, false) == ICCOA_XPORT_NONE);

    mem_pipe_t pipe;
    memset(&pipe, 0, sizeof(pipe));
    pipe.connected = true;
    iccoa_transport_t xport = { &k_mem_pipe_ops, &pipe };

    loopback_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    iccoa_chan_bus_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_channel_open = lb_on_open;
    cbs.on_channel_data = lb_on_data;
    cbs.on_disconnect   = lb_on_disconnect;
    cbs.user            = &sink;

    /* Start in WIFI_DIRECT standby, then switch to USB_AOA on cable plug (50ms flush) */
    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;

    iccoa_chan_bus_t *bus = iccoa_chan_bus_create_wifi(&wcfg, &cbs, 12000u);
    CHECK(bus != NULL);
    CHECK(iccoa_chan_bus_get_mode(bus) == ICCOA_XPORT_WIFI_DIRECT);

    sw_tracker_t sw;
    memset(&sw, 0, sizeof(sw));
    uint64_t t0 = iccoa_monotonic_ms();
    CHECK(iccoa_chan_bus_switch_mode(bus, ICCOA_XPORT_USB_AOA, &xport, NULL,
                                     on_pre_switch, &sw, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS) == ICCOA_OK);
    uint64_t dt = iccoa_monotonic_ms() - t0;
    CHECK(dt >= 40u); /* Honored 50ms flush window */
    CHECK(sw.calls == 1 && sw.last_old == ICCOA_XPORT_WIFI_DIRECT && sw.last_new == ICCOA_XPORT_USB_AOA);
    CHECK(iccoa_chan_bus_get_mode(bus) == ICCOA_XPORT_USB_AOA);
    CHECK(iccoa_chan_bus_get_mux(bus) != NULL);

    /* Feed Ch1 CreateSocketMessage (assign ch=9 -> AUTH 57209) + 8B Mux data frame */
    iccoa_mux_create_sock_msg_t csm;
    csm.port        = ICCOA_PORT_AUTH;
    csm.channel_id  = 9;
    csm.socket_type = ICCOA_MUX_SOCK_TYPE_CLIENT;
    csm.msg_type    = ICCOA_MUX_MSG_TYPE_UCAR;
    uint8_t wire10[10];
    CHECK(iccoa_mux_pack_create_sock(wire10, &csm) == ICCOA_OK);
    mp_push_mux_frame(&pipe, ICCOA_MUX_CH_CONTROL_MUX, wire10, sizeof(wire10));

    const uint8_t usb_payload[] = "WIRED_AOA_MUX_OK";
    mp_push_mux_frame(&pipe, 9u, usb_payload, sizeof(usb_payload) - 1u);

    CHECK(iccoa_chan_bus_poll_once(bus, 10u) == 1); /* Ch1 bind */
    CHECK(iccoa_chan_bus_get_channel_for_port(bus, ICCOA_PORT_AUTH) == 9u);
    CHECK(iccoa_chan_bus_poll_once(bus, 10u) == 1); /* Data on ch=9 */
    CHECK(sink.auth_rx_len == sizeof(usb_payload) - 1u);
    CHECK(memcmp(sink.auth_rx, usb_payload, sizeof(usb_payload) - 1u) == 0);

    /* TX on USB_AOA sends 8B Mux header + payload */
    const uint8_t tx_msg[] = "USB_REPLY_1234";
    CHECK(iccoa_chan_bus_send_port(bus, ICCOA_PORT_AUTH, tx_msg, sizeof(tx_msg) - 1u) == ICCOA_OK);
    CHECK(pipe.tx_len == 8u + (sizeof(tx_msg) - 1u));
    CHECK(iccoa_rd_be32(pipe.tx) == 9u);
    CHECK(iccoa_rd_be32(pipe.tx + 4u) == (uint32_t)(sizeof(tx_msg) - 1u));

    /* Switch back to WIFI_DIRECT standby on USB unplug */
    CHECK(iccoa_chan_bus_switch_mode(bus, ICCOA_XPORT_WIFI_DIRECT, NULL, &wcfg,
                                     on_pre_switch, &sw, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS) == ICCOA_OK);
    CHECK(sw.calls == 2 && sw.last_old == ICCOA_XPORT_USB_AOA && sw.last_new == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_chan_bus_get_mode(bus) == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_chan_bus_get_mux(bus) == NULL);
    CHECK(iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false) > 0u);

    iccoa_chan_bus_stats_t bst;
    iccoa_chan_bus_get_stats(bus, &bst);
    CHECK(bst.mode_switches == 2u);

    iccoa_chan_bus_destroy(bus);
}

/* ============================================================================
 * Test 7: Wireless Edge Cases (QUICK->NEED_NORMAL, Fast 57209 Reconnect, CLI_FAILED)
 * ============================================================================ */

static void test_wifi_reconnect_and_cli_failed(void) {
    printf("[TEST 7] Wireless QUICK->NEED_NORMAL, fast 57209 reconnect & CLI_FAILED fatal disconnect...\n");

    uint16_t p_ctrl = 0u, p_media = 0u, p_sensor = 0u, p_rtsp = 0u, p_uibc = 0u;
    t_sock_t srv_ctrl   = t_listen_tcp(0u, &p_ctrl);
    t_sock_t srv_media  = t_listen_tcp(0u, &p_media);
    t_sock_t srv_sensor = t_listen_tcp(0u, &p_sensor);
    t_sock_t srv_rtsp   = t_listen_tcp(0u, &p_rtsp);
    t_sock_t srv_uibc   = t_listen_tcp(0u, &p_uibc);

    loopback_sink_t sink;
    memset(&sink, 0, sizeof(sink));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                    = "127.0.0.1";
    wcfg.ephemeral_server_ports     = true;
    wcfg.auth_port                  = 0u;
    wcfg.rtp_udp_port               = 0u;
    wcfg.rtp_tcp_port               = 0u;
    wcfg.control_port               = p_ctrl;
    wcfg.media_port                 = p_media;
    wcfg.sensor_port                = p_sensor;
    wcfg.rtsp_port                  = p_rtsp;
    wcfg.uibc_port                  = p_uibc;
    wcfg.connect_attempt_timeout_ms = 150u;
    wcfg.connect_retry_interval_ms  = 30u;
    wcfg.connect_max_retries        = 20u;

    iccoa_chan_bus_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_channel_open     = lb_on_open;
    cbs.on_channel_deferred = lb_on_deferred;
    cbs.on_channel_close    = lb_on_close;
    cbs.on_channel_data     = lb_on_data;
    cbs.on_disconnect       = lb_on_disconnect;
    cbs.on_peer_connected   = lb_on_peer;
    cbs.user                = &sink;

    iccoa_chan_bus_t *bus = iccoa_chan_bus_create_wifi(&wcfg, &cbs, 12000u);
    CHECK(bus != NULL);
    uint16_t bound_auth = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    CHECK(bound_auth > 0u);

    /* 7a. QUICK -> NEED_NORMAL: pre-AuthConfirm close of 57209 MUST NOT trigger fatal disconnect
     *     and MUST keep 57209 listener alive for immediate NORMAL reconnect! */
    t_sock_t ph_auth_q = t_connect_tcp(bound_auth);
    for (int i = 0; i < 20 && sink.open_cnt[port_slot(ICCOA_PORT_AUTH)] < 1; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.peer_cb_cnt == 1);
    T_CLOSE(ph_auth_q);
    for (int i = 0; i < 20 && sink.close_cnt[port_slot(ICCOA_PORT_AUTH)] < 1; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.close_cnt[port_slot(ICCOA_PORT_AUTH)] == 1);
    CHECK(sink.disconnect_cnt == 0);
    CHECK(iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false) == bound_auth);

    /* Immediate NORMAL reconnect on the SAME 57209 listener */
    t_sock_t ph_auth1 = t_connect_tcp(bound_auth);
    for (int i = 0; i < 20 && sink.open_cnt[port_slot(ICCOA_PORT_AUTH)] < 2; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.peer_cb_cnt == 2);
    iccoa_chan_bus_set_auth_confirmed(bus, true);
    T_CLOSE(ph_auth1);

    t_sock_t ph_ctrl1 = T_INVALID_SOCK, ph_media1 = T_INVALID_SOCK, ph_sensor1 = T_INVALID_SOCK;
    for (int i = 0; i < 60 &&
         (sink.open_cnt[port_slot(ICCOA_PORT_CONTROL)] < 1 ||
          sink.open_cnt[port_slot(ICCOA_PORT_MEDIA)] < 1 ||
          sink.open_cnt[port_slot(ICCOA_PORT_SENSOR)] < 1 ||
          ph_ctrl1 == T_INVALID_SOCK || ph_media1 == T_INVALID_SOCK || ph_sensor1 == T_INVALID_SOCK); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
        if (ph_ctrl1   == T_INVALID_SOCK) ph_ctrl1   = t_try_accept(srv_ctrl);
        if (ph_media1  == T_INVALID_SOCK) ph_media1  = t_try_accept(srv_media);
        if (ph_sensor1 == T_INVALID_SOCK) ph_sensor1 = t_try_accept(srv_sensor);
    }
    CHECK(ph_ctrl1 != T_INVALID_SOCK && ph_media1 != T_INVALID_SOCK && ph_sensor1 != T_INVALID_SOCK);

    /* 7b. Fast 2nd 57209 reconnect while session #1 is STILL auth_confirmed & CONTROL open:
     *     MUST cleanly close old cli[] FDs, reset auth_confirmed/control_ready, accept new 57209,
     *     and allow session #2 to connect fresh CONTROL/MEDIA/SENSOR! */
    t_sock_t ph_auth2 = t_connect_tcp(bound_auth);
    for (int i = 0; i < 30 && sink.open_cnt[port_slot(ICCOA_PORT_AUTH)] < 3; i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
    }
    CHECK(sink.peer_cb_cnt == 3);
    CHECK(sink.disconnect_cnt == 0);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_CONTROL) == false);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_MEDIA) == false);
    CHECK(sink.close_cnt[port_slot(ICCOA_PORT_CONTROL)] >= 1);

    /* Verify old phone CONTROL socket observes EOF (proves zero FD leak!) */
    uint8_t eof_probe[8];
    CHECK(t_recv_exact_ms(ph_ctrl1, eof_probe, 1u, 300u) != 0);
    T_CLOSE(ph_ctrl1); T_CLOSE(ph_media1); T_CLOSE(ph_sensor1);

    /* Session #2 completes AuthConfirm -> connects fresh CONTROL/MEDIA/SENSOR */
    iccoa_chan_bus_set_auth_confirmed(bus, true);
    CHECK(iccoa_chan_bus_is_port_deferred(bus, ICCOA_PORT_RTSP) == true);
    T_CLOSE(ph_auth2);

    t_sock_t ph_ctrl2 = T_INVALID_SOCK, ph_media2 = T_INVALID_SOCK, ph_sensor2 = T_INVALID_SOCK;
    for (int i = 0; i < 60 &&
         (sink.open_cnt[port_slot(ICCOA_PORT_CONTROL)] < 2 ||
          sink.open_cnt[port_slot(ICCOA_PORT_MEDIA)] < 2 ||
          sink.open_cnt[port_slot(ICCOA_PORT_SENSOR)] < 2 ||
          ph_ctrl2 == T_INVALID_SOCK || ph_media2 == T_INVALID_SOCK || ph_sensor2 == T_INVALID_SOCK); i++) {
        CHECK(iccoa_chan_bus_poll_once(bus, 20u) >= 0);
        if (ph_ctrl2   == T_INVALID_SOCK) ph_ctrl2   = t_try_accept(srv_ctrl);
        if (ph_media2  == T_INVALID_SOCK) ph_media2  = t_try_accept(srv_media);
        if (ph_sensor2 == T_INVALID_SOCK) ph_sensor2 = t_try_accept(srv_sensor);
    }
    CHECK(ph_ctrl2 != T_INVALID_SOCK && ph_media2 != T_INVALID_SOCK && ph_sensor2 != T_INVALID_SOCK);
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_CONTROL) == true);

    T_CLOSE(ph_ctrl2); T_CLOSE(ph_media2); T_CLOSE(ph_sensor2);
    iccoa_chan_bus_destroy(bus);
    T_CLOSE(srv_ctrl); T_CLOSE(srv_media); T_CLOSE(srv_sensor); T_CLOSE(srv_rtsp); T_CLOSE(srv_uibc);

    /* 7c. CLI_FAILED on critical port (CONTROL 57219) MUST immediately report fatal disconnect
     *     instead of hanging until 12s watchdog! */
    uint16_t dead_ctrl_port = 0u;
    t_sock_t dead_tmp = t_listen_tcp(0u, &dead_ctrl_port);
    T_CLOSE(dead_tmp);

    memset(&sink, 0, sizeof(sink));
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                    = "127.0.0.1";
    wcfg.initial_peer_ip            = "127.0.0.1";
    wcfg.ephemeral_server_ports     = true;
    wcfg.auth_port                  = 0u;
    wcfg.rtp_udp_port               = 0u;
    wcfg.rtp_tcp_port               = 0u;
    wcfg.control_port               = dead_ctrl_port;
    wcfg.media_port                 = dead_ctrl_port;
    wcfg.sensor_port                = dead_ctrl_port;
    wcfg.connect_attempt_timeout_ms = 120u;
    wcfg.connect_retry_interval_ms  = 25u;
    wcfg.connect_max_retries        = 2u;

    bus = iccoa_chan_bus_create_wifi(&wcfg, &cbs, 12000u);
    CHECK(bus != NULL);
    iccoa_chan_bus_set_auth_confirmed(bus, true);

    uint64_t t0 = iccoa_monotonic_ms();
    int frc = 0;
    for (int i = 0; i < 80; i++) {
        frc = iccoa_chan_bus_poll_once(bus, 30u);
        if (frc < 0) break;
    }
    uint64_t dt = iccoa_monotonic_ms() - t0;
    CHECK(frc == ICCOA_ERR_IO);
    CHECK(sink.disconnect_cnt == 1);
    CHECK(sink.last_disconnect_err == ICCOA_ERR_IO);
    CHECK(dt < 3000u); /* Must fail promptly, NEVER wait for 12s watchdog! */

    iccoa_chan_bus_stats_t bst;
    iccoa_chan_bus_get_stats(bus, &bst);
    CHECK(bst.connect_failures >= 1u);
    iccoa_chan_bus_destroy(bus);
}

/* ============================================================================
 * Test 8: Real-Car P2878 v2.0.2 Fixes:
 *   1. Auto-discovery fallback /tmp/ap.config.bcm0 -> /tmp/ap.config.bcm1 (interface=bcm0, Ch6)
 *   2. Parked ClampS=false && backlight=true does NOT lock BLE; backlight=false still hard-stops
 *   3. PF early-boot defer (/tmp/startupFinishedFlag or 25s) + DIOCADDALTQ deferred ALTQ-safe retry
 * ============================================================================ */

static void test_realcar_v202_bcm1_backlight_and_pf_altq(void) {
    printf("[TEST 8] Real-car P2878 v2.0.2 fixes (ap.config.bcm1 fallback, backlight gate, PF DIOCADDALTQ defer)...\n");

    const char *p_bcm0   = "build/test_wifi_tmp/v202_ap.config.bcm0";
    const char *p_bcm1   = "build/test_wifi_tmp/v202_ap.config.bcm1";
    const char *p_bridge = "build/test_wifi_tmp/v202_touch_probe.state";
    const char *p_flag   = "build/test_wifi_tmp/v202_startupFinishedFlag";
    const char *p_tmp    = "build/test_wifi_tmp/v202_pf.conf";
    const char *p_err    = "build/test_wifi_tmp/v202_pf_err.txt";
    const char *p_fail   = "build/test_wifi_tmp/v202_pf_fail.conf";
    rm_file(p_bcm0);
    rm_file(p_bcm1);
    rm_file(p_bridge);
    rm_file(p_flag);
    rm_file(p_tmp);
    rm_file(p_err);
    rm_file(p_fail);

    /* 1. ap.config.bcm0 missing, real P2878 ap.config.bcm1 present (interface=bcm0, hw_mode=g, ch=6) */
    write_text(p_bcm1,
               "interface=bcm0\n"
               "driver=qwdi\n"
               "hw_mode=g\n"
               "channel=6\n"
               "ignore_broadcast_ssid=0\n"
               "ssid=VW_WLAN_8777\n"
               "wpa=2\n"
               "wpa_passphrase=TouaregRealCar88\n");

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.ap_conf_path          = p_bcm0;
    cfg.ap_conf_fallback_path = p_bcm1;
    cfg.bridge_state_path     = p_bridge;
    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    iccoa_wifi_ap_info_t info;
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    CHECK(info.valid == true);
    CHECK(strcmp(info.conf_path, p_bcm1) == 0);
    CHECK(strcmp(info.iface, "bcm0") == 0);
    CHECK(strcmp(info.ssid, "VW_WLAN_8777") == 0);
    CHECK(strcmp(info.psk, "TouaregRealCar88") == 0);
    CHECK(info.channel == 6);
    CHECK(info.freq_mhz == 2437u);
    CHECK(info.ssid_hidden == false);

    /* 1b. If ap.config.bcm0 has wrong interface (bcm2), MUST skip it and still match ap.config.bcm1! */
    write_text(p_bcm0,
               "interface=bcm2\n"
               "channel=36\n"
               "ssid=WrongIfaceAP\n"
               "wpa_passphrase=WrongPass12345\n");
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    CHECK(strcmp(info.conf_path, p_bcm1) == 0);
    CHECK(strcmp(info.ssid, "VW_WLAN_8777") == 0);

    /* 1c. Once ap.config.bcm0 has valid interface=bcm0, primary takes precedence */
    write_text(p_bcm0,
               "interface=bcm0\n"
               "hw_mode=a\n"
               "channel=36\n"
               "ssid=VW_5G_Primary\n"
               "wpa_passphrase=PrimaryPass999\n");
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    CHECK(strcmp(info.conf_path, p_bcm0) == 0);
    CHECK(strcmp(info.ssid, "VW_5G_Primary") == 0);
    CHECK(info.freq_mhz == 5180u);

    /* 2. Parked ClampS=false && backlight=true gate vs backlight=false true sleep */
    /* Exact P2878 14_touch_state.txt snapshot: power_state=OFF, clampS=false, backlight=true */
    write_text(p_bridge,
               "version=1.9.3\n"
               "bundle=VWICCOABridge\n"
               "stage=running\n"
               "block_reason=power_off\n"
               "power_state=OFF\n"
               "power_detail=OFF(poll:ClampS=false)\n"
               "clamp15=false\n"
               "clampS=false\n"
               "backlight=true\n"
               "backlight_paused=false\n"
               "pm_state=1\n"
               "hmi_state=2\n");
    CHECK(iccoa_wifi_ap_read_bridge_backlight(ap) == 1);
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, true) == false);  /* Screen ON -> allow BLE standby! */
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, false) == false);

    /* True black-screen sleep: backlight=false -> MUST hard-stop BLE! */
    write_text(p_bridge,
               "power_state=OFF\n"
               "clamp15=false\n"
               "clampS=false\n"
               "backlight=false\n"
               "backlight_paused=false\n");
    CHECK(iccoa_wifi_ap_read_bridge_backlight(ap) == 0);
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, true) == true);
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, false) == false);

    /* Backlight paused: backlight=true + backlight_paused=true -> MUST hard-stop BLE! */
    write_text(p_bridge,
               "power_state=OFF\n"
               "backlight=true\n"
               "backlight_paused=true\n");
    CHECK(iccoa_wifi_ap_read_bridge_backlight(ap) == 0);
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, true) == true);

    /* Missing bridge file with veh_power_off=true -> safe default true sleep! */
    rm_file(p_bridge);
    CHECK(iccoa_wifi_ap_read_bridge_backlight(ap) == -1);
    CHECK(iccoa_wifi_ap_is_sleep_power_off(ap, true) == true);
    iccoa_wifi_ap_destroy(ap);

    /* 3. PF Early-Boot Defer (/tmp/startupFinishedFlag or 25s) + DIOCADDALTQ ALTQ-Preserving Retry */
    const char *etc_altq =
        "wla2_if = \"bcm0\"\n"
        "set skip on lo0\n"
        "altq on $wla2_if priq bandwidth 300Mb qlimit 400 queue { default_out, default_ack }\n"
        "queue default_out qlimit 50 priority 2 priq(red, default)\n";
    const char *base_live_r =
        "pass quick on lo0 all\n"
        "pass in quick on bcm2 inet proto tcp from any to (bcm2) port {2012, 8080} keep state\n"
        "block drop in quick on bcm0 from any to (bcm0)\n"
        "pass out quick on bcm0 all keep state queue(default_out, default_ack)\n";

    mock_pf_env_t env;
    memset(&env, 0, sizeof(env));
    snprintf(env.live_r, sizeof(env.live_r), "%s", base_live_r);
    snprintf(env.etc_pf, sizeof(env.etc_pf), "%s", etc_altq);
    env.altq_busy_fail_remaining = 1; /* Fail once with DIOCADDALTQ: Resource busy, then succeed! */

    iccoa_wifi_pf_ops_t pf_ops;
    pf_ops.read_live_rules = mock_pf_read_r;
    pf_ops.read_live_nat   = mock_pf_read_n;
    pf_ops.read_etc_pf     = mock_pf_read_etc;
    pf_ops.dry_run_file    = mock_pf_dry_run;
    pf_ops.apply_file      = mock_pf_apply;
    pf_ops.user            = &env;

    iccoa_wifi_ap_config_init(&cfg);
    cfg.pf_tmp_path       = p_tmp;
    cfg.pf_err_path       = p_err;
    cfg.pf_fail_path      = p_fail;
    cfg.startup_flag_path = p_flag;
    cfg.pf_boot_defer_ms  = 25000u;
    cfg.pf_altq_retry_ms  = 5000u;
    cfg.pf_keepalive_ms   = 30000u;
    cfg.pf_ops            = &pf_ops;

    ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    /* 3a. Before startupFinishedFlag and <25s: PF MUST defer cleanly (zero pfctl -f calls!) */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 1000u) == ICCOA_ERR_AGAIN);
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 10000u) == ICCOA_ERR_AGAIN);
    CHECK(env.apply_calls == 0);
    iccoa_wifi_ap_stats_t st;
    iccoa_wifi_ap_get_stats(ap, &st);
    CHECK(st.pf_boot_defers == 2u);

    /* 3b. startupFinishedFlag appears -> attempts strip_q=0 -> hits DIOCADDALTQ busy ->
     *     MUST defer retry instead of immediately falling back to strip_q=1! */
    write_text(p_flag, "1\n");
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 12000u) == ICCOA_ERR_AGAIN);
    CHECK(env.apply_calls == 1); /* Only Pass 0 tried, NOT Pass 1 strip_q=1! */
    iccoa_wifi_ap_get_stats(ap, &st);
    CHECK(st.pf_altq_defers == 1u && st.pf_reloads_fail == 0u && st.pf_reloads_ok == 0u);

    /* Too soon (<5000ms altq retry window): skipped */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 14000u) == ICCOA_OK);
    CHECK(env.apply_calls == 1);

    /* After 5000ms retry delay: ALTQ is free -> succeeds with strip_q=0 (ALTQ + queues preserved!) */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 17500u) == ICCOA_OK);
    CHECK(env.apply_calls == 2);
    CHECK(iccoa_wifi_pf_has_iccoa_rules(env.live_r, "bcm0", 57209u, 15550u) == true);
    CHECK(strstr(env.last_applied, "altq on $wla2_if") != NULL);
    CHECK(strstr(env.last_applied, "queue(default_out, default_ack)") != NULL);
    iccoa_wifi_ap_get_stats(ap, &st);
    CHECK(st.pf_reloads_ok == 1u && st.pf_reloads_fail == 0u);

    /* 3c. Persistent DIOCADDALTQ across >3 retries -> falls back safely to strip_q=1 so never deadlocks */
    snprintf(env.live_r, sizeof(env.live_r), "%s", base_live_r);
    env.altq_busy_fail_remaining = 10;
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 50000u) == ICCOA_ERR_AGAIN); /* defer 1/3 */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 56000u) == ICCOA_ERR_AGAIN); /* defer 2/3 */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 62000u) == ICCOA_ERR_AGAIN); /* defer 3/3 */
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 68000u) == ICCOA_OK);        /* fallback strip_q=1 OK */
    CHECK(strstr(env.last_applied, "altq ") == NULL);
    CHECK(iccoa_wifi_pf_has_iccoa_rules(env.live_r, "bcm0", 57209u, 15550u) == true);

    iccoa_wifi_ap_destroy(ap);

    /* 3d. Boot defer timer fallback (no startupFinishedFlag, succeeds automatically once >=25s elapsed) */
    rm_file(p_flag);
    memset(&env, 0, sizeof(env));
    snprintf(env.live_r, sizeof(env.live_r), "%s", base_live_r);
    snprintf(env.etc_pf, sizeof(env.etc_pf), "%s", "set skip on lo0\n");
    ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 1000u) == ICCOA_ERR_AGAIN);
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 20000u) == ICCOA_ERR_AGAIN);
    CHECK(env.apply_calls == 0);
    CHECK(iccoa_wifi_ap_check_pf_keepalive(ap, 27000u) == ICCOA_OK);
    CHECK(env.apply_calls == 1);
    iccoa_wifi_ap_destroy(ap);

    rm_file(p_bcm0);
    rm_file(p_bcm1);
    rm_file(p_bridge);
    rm_file(p_flag);
    rm_file(p_tmp);
    rm_file(p_err);
    rm_file(p_fail);
}

/* ============================================================================
 * Test 9: v2.0.4 PF Empty/Fail Overwrite Guard + SoftAP 10s Log Deduplication
 * ============================================================================ */

static size_t count_substr(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return 0u;
    size_t cnt = 0u;
    size_t nlen = strlen(needle);
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        cnt++;
        p += nlen;
    }
    return cnt;
}

static void test_v204_pf_empty_fail_guard_and_softap_log_dedup(void) {
    printf("[TEST 9] v2.0.4 PF empty/fail overwrite guard & SoftAP 10s INFO log dedup...\n");

    /* 1. Pure effective-rules detector checks */
    CHECK(iccoa_wifi_pf_has_effective_rules(NULL) == false);
    CHECK(iccoa_wifi_pf_has_effective_rules("") == false);
    CHECK(iccoa_wifi_pf_has_effective_rules("   \r\n\t\n# comment only\n  # another\n") == false);
    CHECK(iccoa_wifi_pf_has_effective_rules("# header\npass quick on lo0 all\n") == true);

    /* 2. PF merge MUST abort (0 dry_run, 0 apply) on read_live_rules fail / empty / comment-only
     *    or read_live_nat fail -> NEVER wipes 62 OEM rules or HiCar rules! */
    const char *p_tmp  = "build/test_wifi_tmp/v204_pf.conf";
    const char *p_err  = "build/test_wifi_tmp/v204_pf_err.txt";
    const char *p_fail = "build/test_wifi_tmp/v204_pf_fail.conf";
    rm_file(p_tmp); rm_file(p_err); rm_file(p_fail);

    const char *oem_and_hicar =
        "pass quick on lo0 all\n"
        "pass in quick on bcm2 inet proto tcp from any to (bcm2) port {2012, 8080} keep state\n"
        "pass in quick on bcm0 inet proto tcp from 10.174.189.0/24 to (bcm0) port 50421 keep state\n"
        "block drop in quick on bcm0 from any to (bcm0)\n"
        "block drop all\n";

    mock_pf_env_t env;
    memset(&env, 0, sizeof(env));
    snprintf(env.etc_pf, sizeof(env.etc_pf), "%s", "set skip on lo0\n");

    iccoa_wifi_pf_ops_t pf_ops;
    pf_ops.read_live_rules = mock_pf_read_r;
    pf_ops.read_live_nat   = mock_pf_read_n;
    pf_ops.read_etc_pf     = mock_pf_read_etc;
    pf_ops.dry_run_file    = mock_pf_dry_run;
    pf_ops.apply_file      = mock_pf_apply;
    pf_ops.user            = &env;

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.pf_tmp_path  = p_tmp;
    cfg.pf_err_path  = p_err;
    cfg.pf_fail_path = p_fail;
    cfg.pf_ops       = &pf_ops;

    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    /* 2a. pfctl -sr non-zero exit (ICCOA_ERR_IO) -> refuse overwrite */
    env.force_read_r_fail = true;
    CHECK(iccoa_wifi_ap_ensure_pf_rules(ap) == ICCOA_ERR_IO);
    CHECK(env.nf_calls == 0 && env.apply_calls == 0);
    env.force_read_r_fail = false;

    /* 2b. pfctl -sr returns ICCOA_OK with empty "" -> refuse overwrite! */
    env.live_r[0] = '\0';
    CHECK(iccoa_wifi_ap_ensure_pf_rules(ap) == ICCOA_ERR_IO);
    CHECK(env.nf_calls == 0 && env.apply_calls == 0);

    /* 2c. pfctl -sr returns whitespace/comment-only -> refuse overwrite! */
    snprintf(env.live_r, sizeof(env.live_r), "   \n# transient empty\n\t\n");
    CHECK(iccoa_wifi_ap_ensure_pf_rules(ap) == ICCOA_ERR_IO);
    CHECK(env.nf_calls == 0 && env.apply_calls == 0);

    /* 2d. pfctl -sr OK with OEM rules, but pfctl -sn fails -> refuse overwrite (preserve NAT)! */
    snprintf(env.live_r, sizeof(env.live_r), "%s", oem_and_hicar);
    env.force_read_n_fail = true;
    CHECK(iccoa_wifi_ap_ensure_pf_rules(ap) == ICCOA_ERR_IO);
    CHECK(env.nf_calls == 0 && env.apply_calls == 0);
    env.force_read_n_fail = false;

    /* 2e. Both -sr (non-empty OEM+HiCar rules) and -sn succeed -> merges cleanly preserving all! */
    CHECK(iccoa_wifi_ap_ensure_pf_rules(ap) == ICCOA_OK);
    CHECK(env.nf_calls == 1 && env.apply_calls == 1);
    CHECK(strstr(env.last_applied, "port {2012, 8080}") != NULL);
    CHECK(strstr(env.last_applied, "port 50421") != NULL);
    CHECK(iccoa_wifi_pf_has_iccoa_rules(env.live_r, "bcm0", 57209u, 15550u) == true);

    iccoa_wifi_ap_destroy(ap);
    rm_file(p_tmp); rm_file(p_err); rm_file(p_fail);

    /* 3. SoftAP Loaded INFO deduplication (0 spam on unchanged 10s refresh, re-logs on change, 0 PSK leak) */
    const char *p_conf = "build/test_wifi_tmp/v204_ap.config.bcm0";
    const char *p_log  = "build/test_wifi_tmp/v204_softap_dedup.log";
    const char *psk1   = "TouaregSecretKey11";
    const char *psk2   = "TouaregSecretKey22"; /* Same length as psk1 to verify content diff! */
    rm_file(p_conf);
    rm_file(p_log);

    write_text(p_conf,
               "interface=bcm0\n"
               "hw_mode=g\n"
               "channel=6\n"
               "ignore_broadcast_ssid=0\n"
               "ssid=VW_WLAN_8777\n"
               "wpa_passphrase=TouaregSecretKey11\n");

    iccoa_log_init(p_log, ICCOA_LOG_INFO, false);
    iccoa_wifi_ap_config_init(&cfg);
    cfg.ap_conf_path          = p_conf;
    cfg.ap_conf_fallback_path = "";
    ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    iccoa_wifi_ap_info_t info;
    /* Initial load -> logs 1st INFO */
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    /* 5 repeated refreshes with identical AP config -> MUST emit 0 additional INFO lines! */
    for (int i = 0; i < 5; i++) {
        CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    }

    /* Change channel 6 -> 36 -> logs 2nd INFO */
    write_text(p_conf,
               "interface=bcm0\n"
               "hw_mode=a\n"
               "channel=36\n"
               "ignore_broadcast_ssid=0\n"
               "ssid=VW_WLAN_8777\n"
               "wpa_passphrase=TouaregSecretKey11\n");
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK); /* unchanged -> no duplicate */

    /* Change PSK content (same 18-char length!) -> logs 3rd INFO (without leaking PSK!) */
    write_text(p_conf,
               "interface=bcm0\n"
               "hw_mode=a\n"
               "channel=36\n"
               "ignore_broadcast_ssid=0\n"
               "ssid=VW_WLAN_8777\n"
               "wpa_passphrase=TouaregSecretKey22\n");
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_refresh_info(ap, &info) == ICCOA_OK); /* unchanged -> no duplicate */

    iccoa_wifi_ap_destroy(ap);
    iccoa_log_close();

    char lbuf[16384];
    CHECK(read_text(p_log, lbuf, sizeof(lbuf)) > 0u);
    CHECK(count_substr(lbuf, "Loaded SoftAP bcm0") == 3u);
    CHECK(strstr(lbuf, psk1) == NULL);
    CHECK(strstr(lbuf, psk2) == NULL);

    rm_file(p_conf);
    rm_file(p_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
}

/* ============================================================================
 * Test 10: v2.0.7 bcm2 AP_SCAN 0/1 Scan Suppression + 15s Refresh + Audio QoS
 * ============================================================================ */

typedef struct mock_wpa_spy {
    char cmds[16][64];
    char last_path[128];
    int  count;
} mock_wpa_spy_t;

static int mock_wpa_cmd_cb(void *user, const char *ctrl_path,
                           const char *cmd, char *reply, size_t reply_cap) {
    mock_wpa_spy_t *s = (mock_wpa_spy_t *)user;
    if (s->count < 16) {
        snprintf(s->cmds[s->count], sizeof(s->cmds[0]), "%s", cmd ? cmd : "");
    }
    s->count++;
    snprintf(s->last_path, sizeof(s->last_path), "%s", ctrl_path ? ctrl_path : "");
    if (reply && reply_cap > 0u) {
        snprintf(reply, reply_cap, "OK");
    }
    return ICCOA_OK;
}

static void test_v207_bcm2_scan_suppress_and_media_qos(void) {
    printf("[TEST 10] v2.0.7 bcm2 AP_SCAN 0/1 scan suppression, 15s keepalive & MEDIA QoS constants...\n");

    CHECK(ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES == 1048576u);
    CHECK(ICCOA_CHAN_BUS_MEDIA_RCVBUF_BYTES == 262144u);
    CHECK(ICCOA_CHAN_BUS_TOS_AUDIO_EF == 0xB8);
    CHECK(ICCOA_CHAN_BUS_TOS_VIDEO_AF41 == 0x88);
    CHECK(ICCOA_CHAN_BUS_MEDIA_DRAIN_MAX == 16);
    CHECK(ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX == 16);
    CHECK(ICCOA_WIFI_BCM2_SCAN_STREAMING_SEC == 300);
    CHECK(ICCOA_WIFI_BCM2_SCAN_IDLE_SEC == 15);
    CHECK(ICCOA_WIFI_BCM2_SUPPRESS_REFRESH_MS == 15000u);

    mock_wpa_spy_t spy;
    memset(&spy, 0, sizeof(spy));

    const char *p_owner = "build/test_wifi_tmp/v207_owner.state";
    const char *p_hicar = "build/test_wifi_tmp/v207_hicar.flag";
    const char *p_cp    = "build/test_wifi_tmp/v207_cp.flag";
    const char *p_cl    = "build/test_wifi_tmp/v207_cl.flag";
    rm_file(p_owner); rm_file(p_hicar); rm_file(p_cp); rm_file(p_cl);

    iccoa_wifi_ap_config_t cfg;
    iccoa_wifi_ap_config_init(&cfg);
    cfg.proj_owner_path     = p_owner;
    cfg.hicar_active_path   = p_hicar;
    cfg.carplay_active_path = p_cp;
    cfg.cl_status_path      = p_cl;
    cfg.wpa_bcm2_ctrl_path  = "/var/run/wpa_supplicant/bcm2";
    cfg.wpa_cmd_fn          = mock_wpa_cmd_cb;
    cfg.wpa_cmd_user        = &spy;

    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&cfg);
    CHECK(ap != NULL);

    /* Enter wireless session -> MUST send AP_SCAN 0 + SCAN_INTERVAL 300 */
    CHECK(iccoa_wifi_ap_on_session_start(ap) == ICCOA_OK);
    CHECK(spy.count == 2);
    CHECK(strcmp(spy.cmds[0], "AP_SCAN 0") == 0);
    CHECK(strcmp(spy.cmds[1], "SCAN_INTERVAL 300") == 0);
    CHECK(strcmp(spy.last_path, "/var/run/wpa_supplicant/bcm2") == 0);

    iccoa_wifi_ap_stats_t ast;
    iccoa_wifi_ap_get_stats(ap, &ast);
    CHECK(ast.bcm2_scan_backed_off == true && ast.wpa_cmds_ok == 2u);

    /* Periodic 15s keepalive refresh -> re-issues AP_SCAN 0 + SCAN_INTERVAL 300 */
    CHECK(iccoa_wifi_ap_refresh_bcm2_scan_suppress(ap) == ICCOA_OK);
    CHECK(spy.count == 4);
    CHECK(strcmp(spy.cmds[2], "AP_SCAN 0") == 0);
    CHECK(strcmp(spy.cmds[3], "SCAN_INTERVAL 300") == 0);

    /* Exit wireless session -> MUST restore AP_SCAN 1 + SCAN_INTERVAL 15 */
    iccoa_wifi_ap_on_session_end(ap);
    CHECK(spy.count == 6);
    CHECK(strcmp(spy.cmds[4], "AP_SCAN 1") == 0);
    CHECK(strcmp(spy.cmds[5], "SCAN_INTERVAL 15") == 0);

    iccoa_wifi_ap_get_stats(ap, &ast);
    CHECK(ast.bcm2_scan_backed_off == false && ast.wpa_cmds_ok == 6u);

    iccoa_wifi_ap_destroy(ap);
    rm_file(p_owner);
}

/* ============================================================================
 * Test 11: v2.0.8 RTP_TCP (15550/TCP) 1MB RCVBUF, Bounded 16-Read Drain Loop,
 *          EAGAIN Early Exit, MEDIA-Before-RTP Priority & Peer Close Handling
 * ============================================================================ */

typedef struct rtp_drain_sink {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    int      rtp_callbacks;
    int      media_callbacks;
    int      rtp_open_cnt;
    int      rtp_close_cnt;
    int      media_open_cnt;
    int32_t  order[64];
    int      order_cnt;
} rtp_drain_sink_t;

static void rd_on_open(void *u, int32_t port, uint32_t ch, uint8_t msg_type) {
    (void)ch; (void)msg_type;
    rtp_drain_sink_t *s = (rtp_drain_sink_t *)u;
    if (port == ICCOA_PORT_RTP)   s->rtp_open_cnt++;
    if (port == ICCOA_PORT_MEDIA) s->media_open_cnt++;
}

static void rd_on_close(void *u, int32_t port, uint32_t ch) {
    (void)ch;
    rtp_drain_sink_t *s = (rtp_drain_sink_t *)u;
    if (port == ICCOA_PORT_RTP) s->rtp_close_cnt++;
}

static void rd_on_data(void *u, int32_t port, uint32_t ch, const uint8_t *data, size_t len) {
    (void)ch;
    rtp_drain_sink_t *s = (rtp_drain_sink_t *)u;
    if (s->order_cnt < 64) {
        s->order[s->order_cnt++] = port;
    }
    if (port == ICCOA_PORT_RTP) {
        s->rtp_callbacks++;
        if (s->buf && s->len + len <= s->cap) {
            memcpy(s->buf + s->len, data, len);
        }
        s->len += len;
    } else if (port == ICCOA_PORT_MEDIA) {
        s->media_callbacks++;
    }
}

static void test_v208_rtp_tcp_1mb_rcvbuf_and_bounded_drain(void) {
    printf("[TEST 11] v2.0.8 RTP_TCP 1MB RCVBUF, bounded 16-read drain, EAGAIN early exit & MEDIA priority...\n");

    CHECK(ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES == 1048576u);
    CHECK(ICCOA_CHAN_BUS_MEDIA_RCVBUF_BYTES == 262144u);
    CHECK(ICCOA_CHAN_BUS_TOS_AUDIO_EF == 0xB8);
    CHECK(ICCOA_CHAN_BUS_TOS_VIDEO_AF41 == 0x88);
    CHECK(ICCOA_CHAN_BUS_MEDIA_DRAIN_MAX == 16);
    CHECK(ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX == 16);

    uint16_t p_ctrl = 0u, p_media = 0u, p_sensor = 0u, p_rtsp = 0u, p_uibc = 0u;
    t_sock_t srv_ctrl   = t_listen_tcp(0u, &p_ctrl);
    t_sock_t srv_media  = t_listen_tcp(0u, &p_media);
    t_sock_t srv_sensor = t_listen_tcp(0u, &p_sensor);
    t_sock_t srv_rtsp   = t_listen_tcp(0u, &p_rtsp);
    t_sock_t srv_uibc   = t_listen_tcp(0u, &p_uibc);

    const size_t k_big_len = 20u * 16384u; /* 327,680 B > 16 * 16384 B (262,144 B) */
    uint8_t *rx_storage = (uint8_t *)malloc(k_big_len + 65536u);
    uint8_t *tx_payload = (uint8_t *)malloc(k_big_len);
    CHECK(rx_storage != NULL && tx_payload != NULL);
    for (size_t i = 0u; i < k_big_len; i++) {
        tx_payload[i] = (uint8_t)((i * 31u + 17u) & 0xFFu);
    }

    rtp_drain_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    sink.buf = rx_storage;
    sink.cap = k_big_len + 65536u;

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.enable_rtp_udp         = false;
    wcfg.enable_rtp_tcp         = true;
    wcfg.control_port           = p_ctrl;
    wcfg.media_port             = p_media;
    wcfg.sensor_port            = p_sensor;
    wcfg.rtsp_port              = p_rtsp;
    wcfg.uibc_port              = p_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    iccoa_chan_bus_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_channel_open  = rd_on_open;
    cbs.on_channel_close = rd_on_close;
    cbs.on_channel_data  = rd_on_data;
    cbs.user             = &sink;

    iccoa_chan_bus_t *bus = iccoa_chan_bus_create_wifi(&wcfg, &cbs, 30000u);
    CHECK(bus != NULL);

    uint16_t auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t rtp_tcp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, false);
    CHECK(auth_port != 0u && rtp_tcp_port != 0u);

    /* Connect AUTH & confirm so outbound MEDIA (57229) connects cleanly */
    t_sock_t cli_auth = t_connect_tcp(auth_port);
    for (int i = 0; i < 20 && !iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_AUTH); i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(iccoa_chan_bus_is_port_open(bus, ICCOA_PORT_AUTH));
    iccoa_chan_bus_set_auth_confirmed(bus, true);

    t_sock_t acc_ctrl = T_INVALID_SOCK, acc_media = T_INVALID_SOCK, acc_sensor = T_INVALID_SOCK;
    for (int i = 0; i < 50 && (acc_ctrl == T_INVALID_SOCK || acc_media == T_INVALID_SOCK); i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
        if (acc_ctrl   == T_INVALID_SOCK) acc_ctrl   = t_try_accept(srv_ctrl);
        if (acc_media  == T_INVALID_SOCK) acc_media  = t_try_accept(srv_media);
        if (acc_sensor == T_INVALID_SOCK) acc_sensor = t_try_accept(srv_sensor);
    }
    CHECK(acc_ctrl != T_INVALID_SOCK && acc_media != T_INVALID_SOCK);
    for (int i = 0; i < 20 && sink.media_open_cnt == 0; i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(sink.media_open_cnt == 1);

    /* Connect RTP_TCP (15550/TCP) client with 1MB send buffer */
    t_sock_t cli_rtp = t_connect_tcp(rtp_tcp_port);
    int sndbuf = (int)ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES;
    (void)setsockopt(cli_rtp, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf, (int)sizeof(sndbuf));
    for (int i = 0; i < 20 && sink.rtp_open_cnt == 0; i++) {
        (void)iccoa_chan_bus_poll_once(bus, 20u);
    }
    CHECK(sink.rtp_open_cnt == 1);

    /* 11a. Multi-chunk burst (< 16*16KB) MUST drain completely in ONE poll & stop early on EAGAIN */
    const size_t k_burst_len = 3u * 16384u + 321u; /* 49,473 bytes -> 4 recv() chunks + EAGAIN */
    sink.len = 0u;
    sink.rtp_callbacks = 0;
    CHECK(t_send_all(cli_rtp, tx_payload, k_burst_len) == 0);
    iccoa_sleep_ms(20u);
    CHECK(iccoa_chan_bus_poll_once(bus, 100u) == 1);
    CHECK(sink.len == k_burst_len);
    CHECK(sink.rtp_callbacks >= 4 && sink.rtp_callbacks < ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX);
    CHECK(memcmp(rx_storage, tx_payload, k_burst_len) == 0);
    CHECK(iccoa_chan_bus_poll_once(bus, 15u) == 0); /* EAGAIN idle confirmed */

    /* 11b. Oversized burst (20 * 16KB = 320KB) MUST cap at 16 recv() calls (<= 256KB) in 1st poll,
     *      then drain remaining 64KB cleanly on 2nd poll with 0 byte loss! */
    sink.len = 0u;
    sink.rtp_callbacks = 0;
    iccoa_chan_bus_stats_t st0, st1;
    iccoa_chan_bus_get_stats(bus, &st0);

    CHECK(t_send_all(cli_rtp, tx_payload, k_big_len) == 0);
    iccoa_sleep_ms(25u);

    CHECK(iccoa_chan_bus_poll_once(bus, 100u) == 1);
    iccoa_chan_bus_get_stats(bus, &st1);
    int chunks_poll1 = sink.rtp_callbacks;
    size_t bytes_poll1 = sink.len;
    CHECK(chunks_poll1 == ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX);
    CHECK((st1.rtp_tcp_chunks_rx - st0.rtp_tcp_chunks_rx) == (uint64_t)ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX);
    CHECK(bytes_poll1 > 0u && bytes_poll1 <= (size_t)ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX * 16384u);
    CHECK(bytes_poll1 < k_big_len); /* Proves strict 16-read upper bound! */

    /* Subsequent poll drains the rest cleanly and exits on EAGAIN */
    for (int p = 0; p < 5 && sink.len < k_big_len; p++) {
        (void)iccoa_chan_bus_poll_once(bus, 100u);
    }
    CHECK(sink.len == k_big_len);
    CHECK(memcmp(rx_storage, tx_payload, k_big_len) == 0);

    /* 11c. MEDIA (57229/TCP) MUST still be dispatched BEFORE RTP_TCP (15550/TCP) in the same poll */
    sink.order_cnt = 0;
    sink.media_callbacks = 0;
    sink.rtp_callbacks = 0;
    const uint8_t media_pkt[16] = "AUDIO_PRIO_V208";
    const uint8_t rtp_pkt[16]   = "VIDEO_TCP_V208!";
    CHECK(t_send_all(acc_media, media_pkt, sizeof(media_pkt)) == 0);
    CHECK(t_send_all(cli_rtp,   rtp_pkt,   sizeof(rtp_pkt))   == 0);
    iccoa_sleep_ms(20u);
    CHECK(iccoa_chan_bus_poll_once(bus, 100u) == 1);
    CHECK(sink.media_callbacks >= 1 && sink.rtp_callbacks >= 1);
    CHECK(sink.order_cnt >= 2 && sink.order[0] == ICCOA_PORT_MEDIA);

    /* 11d. Peer close mid-drain immediately terminates loop & triggers on_channel_close(RTP) */
    sink.len = 0u;
    sink.rtp_close_cnt = 0;
    CHECK(t_send_all(cli_rtp, tx_payload, 1000u) == 0);
    T_CLOSE(cli_rtp);
    iccoa_sleep_ms(15u);
    for (int p = 0; p < 4 && sink.rtp_close_cnt == 0; p++) {
        (void)iccoa_chan_bus_poll_once(bus, 100u);
    }
    CHECK(sink.len == 1000u && sink.rtp_close_cnt == 1);

    iccoa_chan_bus_destroy(bus);
    T_CLOSE(cli_auth);
    T_CLOSE(acc_ctrl); T_CLOSE(acc_media); T_CLOSE(acc_sensor);
    T_CLOSE(srv_ctrl); T_CLOSE(srv_media); T_CLOSE(srv_sensor);
    T_CLOSE(srv_rtsp); T_CLOSE(srv_uibc);
    free(rx_storage);
    free(tx_payload);
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    ensure_tmp_dir();
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);

    test_ap_config_parser();
    test_pf_merge_and_keepalive();
    test_castd_stop_nonblocking();
    test_symmetric_interlocks();
    test_wifi_direct_full_loopback();
    test_usb_passthrough_and_mode_switch();
    test_wifi_reconnect_and_cli_failed();
    test_realcar_v202_bcm1_backlight_and_pf_altq();
    test_v204_pf_empty_fail_guard_and_softap_log_dedup();
    test_v207_bcm2_scan_suppress_and_media_qos();
    test_v208_rtp_tcp_1mb_rcvbuf_and_bounded_drain();

    printf("\n============================================================\n");
    printf("[PASS] test_wifi_bus: ALL 11 SUITES / %d ASSERTIONS PASSED!\n", g_checks);
    printf("============================================================\n");

    iccoa_log_close();
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
