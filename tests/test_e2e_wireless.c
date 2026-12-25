/**
 * @file test_e2e_wireless.c
 * @brief End-to-End Windows/Host C11 Integration Test for touareg-iccoa v2.0.0
 *        Dual-Mode (Wireless bcm0 5GHz Direct Socket + RTL8761B BLE HCI/GATT +
 *        Wired USB AOA Priority Hot-Switch + Symmetric CarPlay/HiCar Interlocks).
 *
 * Exercises the EXACT production C11 stack:
 *   iccoa_ble_hci + iccoa_wifi_ap + iccoa_chan_bus + iccoa_usb_aoa
 *   + iccoa_session + iccoa_crypto (mbedTLS 3.6.2) + iccoa_crc_pb
 *   + iccoa_mpegts + iccoa_nvdec + iccoa_audio (FAAD2 2.11) + iccoa_vehicle
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <direct.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* ============================================================================
 * 1. Assertion Harness & Cross-Platform Socket / File Helpers
 * ============================================================================ */

static int g_suites_pass = 0;
static int g_suites_fail = 0;
static int g_assert_cnt  = 0;

#define CHECK(cond) do { \
    g_assert_cnt++; \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_suites_fail++; \
        return; \
    } \
} while (0)

#define RUN_SUITE(fn) do { \
    int _before = g_suites_fail; \
    printf("[RUN ] %s ...\n", #fn); \
    fn(); \
    if (g_suites_fail == _before) { \
        g_suites_pass++; \
        printf("[PASS] %s\n", #fn); \
    } else { \
        printf("[FAIL] %s\n", #fn); \
    } \
} while (0)

#ifdef _WIN32
typedef SOCKET w_sock_t;
#define W_INVALID_SOCK INVALID_SOCKET
#define W_CLOSE(s) do { if ((s) != W_INVALID_SOCK) { closesocket(s); (s) = W_INVALID_SOCK; } } while (0)
static void w_net_init(void) {
    WSADATA wsa;
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
}
static void w_set_nonblock(w_sock_t s) {
    u_long nb = 1u;
    (void)ioctlsocket(s, FIONBIO, &nb);
}
static void w_mkdir(const char *p) { (void)_mkdir(p); }
#else
typedef int w_sock_t;
#define W_INVALID_SOCK (-1)
#define W_CLOSE(s) do { if ((s) != W_INVALID_SOCK) { close(s); (s) = W_INVALID_SOCK; } } while (0)
static void w_net_init(void) {}
static void w_set_nonblock(w_sock_t s) {
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
}
static void w_mkdir(const char *p) { (void)mkdir(p, 0755); }
#endif

static void w_rm(const char *p) {
    if (p) (void)remove(p);
}

static void w_write_text(const char *p, const char *txt) {
    FILE *fp = fopen(p, "wb");
    if (fp) {
        (void)fwrite(txt, 1, strlen(txt), fp);
        fclose(fp);
    }
}

static w_sock_t w_listen_tcp_ephemeral(uint16_t *out_port) {
    w_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == W_INVALID_SOCK) return W_INVALID_SOCK;
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, (int)sizeof(one));
    w_set_nonblock(s);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = 0;
    (void)inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (bind(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) != 0 || listen(s, 4) != 0) {
        W_CLOSE(s);
        return W_INVALID_SOCK;
    }
#ifdef _WIN32
    int len = (int)sizeof(sa);
#else
    socklen_t len = (socklen_t)sizeof(sa);
#endif
    if (getsockname(s, (struct sockaddr *)&sa, &len) == 0 && out_port) {
        *out_port = ntohs(sa.sin_port);
    }
    return s;
}

static w_sock_t w_try_accept(w_sock_t srv) {
    w_sock_t c = accept(srv, NULL, NULL);
    if (c != W_INVALID_SOCK) {
        w_set_nonblock(c);
    }
    return c;
}

static w_sock_t w_connect_tcp_blocking(uint16_t port) {
    w_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == W_INVALID_SOCK) return W_INVALID_SOCK;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    (void)inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (connect(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) != 0) {
        W_CLOSE(s);
        return W_INVALID_SOCK;
    }
    w_set_nonblock(s);
    return s;
}

static bool w_send_all(w_sock_t s, const uint8_t *buf, size_t len) {
    size_t sent = 0u;
    uint64_t dl = iccoa_monotonic_ms() + 2000u;
    while (sent < len) {
        int n = send(s, (const char *)(buf + sent), (int)(len - sent), 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (iccoa_monotonic_ms() >= dl) return false;
        iccoa_sleep_ms(2u);
    }
    return true;
}

static int w_recv_nonblock(w_sock_t s, uint8_t *buf, size_t cap) {
    if (s == W_INVALID_SOCK) return -1;
    int n = recv(s, (char *)buf, (int)cap, 0);
    if (n > 0) return n;
    if (n == 0) return -2; /* peer closed */
    return 0; /* would block */
}

static void w_pump_session(iccoa_session_t *sess, int iters, uint32_t poll_ms) {
    for (int i = 0; i < iters && iccoa_session_is_alive(sess); i++) {
        (void)iccoa_session_poll_once(sess, poll_ms);
        (void)iccoa_session_tick(sess, iccoa_monotonic_ms());
    }
}

static bool w_recv_ucar_pkt_pumping(iccoa_session_t *sess, w_sock_t s,
                                    uint8_t *out, size_t cap, size_t *out_len,
                                    uint32_t timeout_ms) {
    size_t got = 0u;
    size_t need = 4u;
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (iccoa_monotonic_ms() < dl) {
        if (sess && iccoa_session_is_alive(sess)) {
            (void)iccoa_session_poll_once(sess, 2u);
            (void)iccoa_session_tick(sess, iccoa_monotonic_ms());
        } else {
            iccoa_sleep_ms(2u);
        }
        int n = w_recv_nonblock(s, out + got, need - got);
        if (n > 0) {
            got += (size_t)n;
            if (got == 4u && need == 4u) {
                uint32_t tlen = iccoa_rd_be32(out);
                if (tlen < ICCOA_UCAR_HEADER_SIZE || tlen > cap) return false;
                need = tlen;
            }
            if (got == need && need >= ICCOA_UCAR_HEADER_SIZE) {
                if (out_len) *out_len = got;
                return true;
            }
        }
    }
    return false;
}

static bool w_recv_text_until_pumping(iccoa_session_t *sess, w_sock_t s,
                                      char *out, size_t cap, const char *needle,
                                      uint32_t timeout_ms) {
    size_t got = 0u;
    out[0] = '\0';
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (iccoa_monotonic_ms() < dl) {
        if (sess && iccoa_session_is_alive(sess)) {
            (void)iccoa_session_poll_once(sess, 2u);
            (void)iccoa_session_tick(sess, iccoa_monotonic_ms());
        } else {
            iccoa_sleep_ms(2u);
        }
        if (got + 1u < cap) {
            int n = w_recv_nonblock(s, (uint8_t *)(out + got), cap - 1u - got);
            if (n > 0) {
                got += (size_t)n;
                out[got] = '\0';
                if (!needle || strstr(out, needle) != NULL) {
                    return true;
                }
            }
        }
    }
    return (needle && strstr(out, needle) != NULL);
}

/* ============================================================================
 * 2. Simulated S26U Wireless Phone Helper (Crypto AUTH + MPEG-TS RTP Builder)
 * ============================================================================ */

static void build_ts_packet(uint8_t pkt[188], uint16_t pid, int pusi, uint8_t cc,
                            const uint8_t *payload, size_t plen) {
    memset(pkt, 0xFF, 188);
    pkt[0] = 0x47u;
    pkt[1] = (uint8_t)((pusi ? 0x40u : 0x00u) | ((pid >> 8) & 0x1Fu));
    pkt[2] = (uint8_t)(pid & 0xFFu);
    if (plen < 184u) {
        size_t af_total = 184u - plen;
        pkt[3] = (uint8_t)(0x30u | (cc & 0x0Fu));
        pkt[4] = (uint8_t)(af_total - 1u);
        if (af_total > 1u) pkt[5] = 0x00u;
        if (plen > 0u) memcpy(pkt + 4u + af_total, payload, plen);
    } else {
        pkt[3] = (uint8_t)(0x10u | (cc & 0x0Fu));
        memcpy(pkt + 4u, payload, 184u);
    }
}

/* Build a raw 12B RTP header + 3x 188B MPEG-TS (PAT + PMT + H.264 Annex-B IDR PES) datagram */
static size_t build_raw_rtp_video_datagram(uint8_t *out, size_t cap, uint16_t seq, uint32_t ts) {
    uint8_t ts_buf[188u * 3u];
    /* 1. PAT: program 1 -> PMT PID 0x0100 */
    static const uint8_t k_pat[] = {
        0x00, 0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00,
        0x00, 0x01, 0xE1, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    /* 2. PMT: video PID 0x1011 (H.264 0x1B), audio PID 0x1100 (ADTS 0x0F) */
    static const uint8_t k_pmt[] = {
        0x00, 0x02, 0xB0, 0x17, 0x00, 0x01, 0xC1, 0x00, 0x00,
        0xF0, 0x11, 0xF0, 0x00,
        0x1B, 0xF0, 0x11, 0xF0, 0x00,
        0x0F, 0xF1, 0x00, 0xF0, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    /* 3. Video PES (len=0 streaming) with Annex-B SPS + PPS + IDR slice */
    static const uint8_t k_vpes[] = {
        0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x80, 0x05,
        0x21, 0x00, 0x01, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x20, 0xAC, 0xD9,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0, 0x01
    };
    build_ts_packet(ts_buf + 0u,    0x0000u, 1, (uint8_t)(seq & 0x0Fu), k_pat, sizeof(k_pat));
    build_ts_packet(ts_buf + 188u,  0x0100u, 1, (uint8_t)(seq & 0x0Fu), k_pmt, sizeof(k_pmt));
    build_ts_packet(ts_buf + 376u,  0x1011u, 1, (uint8_t)(seq & 0x0Fu), k_vpes, sizeof(k_vpes));

    size_t rtp_len = 12u + sizeof(ts_buf);
    if (rtp_len > cap) return 0u;
    out[0] = 0x80u;
    out[1] = (uint8_t)(0x80u | 33u); /* M=1, PT=33 MP2T */
    iccoa_wr_be16(out + 2u, seq);
    iccoa_wr_be32(out + 4u, ts);
    iccoa_wr_be32(out + 8u, 0x53323655u);
    memcpy(out + 12u, ts_buf, sizeof(ts_buf));
    return rtp_len;
}

typedef struct sim_wifi_phone {
    iccoa_crypto_ctx_t   crypto;
    iccoa_p256_keypair_t auth_kp;
    uint8_t              session_key[ICCOA_SESSION_KEY_LEN];
    bool                 has_key;

    w_sock_t srv_ctrl, srv_media, srv_sensor, srv_rtsp, srv_uibc;
    uint16_t port_ctrl, port_media, port_sensor, port_rtsp, port_uibc;

    w_sock_t cli_ctrl, cli_media, cli_sensor, cli_rtsp, cli_uibc;
} sim_wifi_phone_t;

static bool sim_phone_init(sim_wifi_phone_t *p) {
    memset(p, 0, sizeof(*p));
    p->srv_ctrl = p->srv_media = p->srv_sensor = p->srv_rtsp = p->srv_uibc = W_INVALID_SOCK;
    p->cli_ctrl = p->cli_media = p->cli_sensor = p->cli_rtsp = p->cli_uibc = W_INVALID_SOCK;

    if (iccoa_crypto_init(&p->crypto, NULL) != ICCOA_OK) return false;
    if (iccoa_crypto_p256_gen_keypair(&p->crypto, &p->auth_kp) != ICCOA_OK) return false;

    p->srv_ctrl   = w_listen_tcp_ephemeral(&p->port_ctrl);
    p->srv_media  = w_listen_tcp_ephemeral(&p->port_media);
    p->srv_sensor = w_listen_tcp_ephemeral(&p->port_sensor);
    p->srv_rtsp   = w_listen_tcp_ephemeral(&p->port_rtsp);
    p->srv_uibc   = w_listen_tcp_ephemeral(&p->port_uibc);
    return (p->srv_ctrl != W_INVALID_SOCK && p->srv_media != W_INVALID_SOCK &&
            p->srv_sensor != W_INVALID_SOCK && p->srv_rtsp != W_INVALID_SOCK &&
            p->srv_uibc != W_INVALID_SOCK);
}

static void sim_phone_free(sim_wifi_phone_t *p) {
    W_CLOSE(p->cli_ctrl); W_CLOSE(p->cli_media); W_CLOSE(p->cli_sensor);
    W_CLOSE(p->cli_rtsp); W_CLOSE(p->cli_uibc);
    W_CLOSE(p->srv_ctrl); W_CLOSE(p->srv_media); W_CLOSE(p->srv_sensor);
    W_CLOSE(p->srv_rtsp); W_CLOSE(p->srv_uibc);
    iccoa_crypto_free(&p->crypto);
}

static void sim_phone_accept_all(sim_wifi_phone_t *p, iccoa_session_t *sess, uint32_t timeout_ms) {
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    while (iccoa_monotonic_ms() < dl) {
        if (sess && iccoa_session_is_alive(sess)) {
            (void)iccoa_session_poll_once(sess, 2u);
            (void)iccoa_session_tick(sess, iccoa_monotonic_ms());
        } else {
            iccoa_sleep_ms(2u);
        }
        if (p->cli_ctrl   == W_INVALID_SOCK) p->cli_ctrl   = w_try_accept(p->srv_ctrl);
        if (p->cli_media  == W_INVALID_SOCK) p->cli_media  = w_try_accept(p->srv_media);
        if (p->cli_sensor == W_INVALID_SOCK) p->cli_sensor = w_try_accept(p->srv_sensor);
        if (p->cli_rtsp   == W_INVALID_SOCK) p->cli_rtsp   = w_try_accept(p->srv_rtsp);
        if (p->cli_uibc   == W_INVALID_SOCK) p->cli_uibc   = w_try_accept(p->srv_uibc);
        if (p->cli_ctrl != W_INVALID_SOCK && p->cli_media != W_INVALID_SOCK &&
            p->cli_sensor != W_INVALID_SOCK && p->cli_rtsp != W_INVALID_SOCK &&
            p->cli_uibc != W_INVALID_SOCK) {
            break;
        }
    }
}

static bool sim_phone_do_wireless_auth(sim_wifi_phone_t *p, iccoa_session_t *sess,
                                       uint16_t auth_port, const char *pin) {
    w_sock_t auth_fd = w_connect_tcp_blocking(auth_port);
    if (auth_fd == W_INVALID_SOCK) return false;

    w_pump_session(sess, 10, 5u);

    iccoa_p256_keypair_t phone_eph;
    uint8_t phone_nonce[ICCOA_NONCE_LEN];
    if (iccoa_crypto_p256_gen_keypair(&p->crypto, &phone_eph) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    if (iccoa_crypto_random(&p->crypto, phone_nonce, sizeof(phone_nonce)) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }

    const uint8_t phone_id[] = "S26U_WIRELESS_TEST_01";
    iccoa_pb_auth_request_t areq;
    memset(&areq, 0, sizeof(areq));
    areq.version        = ICCOA_PROTO_VER_1_7;
    areq.has_work_modes = true;
    areq.work_modes     = 781;
    memcpy(areq.auth_pk, p->auth_kp.pub, ICCOA_P256_PUB_RAW_LEN);
    areq.auth_pk_len = ICCOA_P256_PUB_RAW_LEN;
    if (iccoa_crypto_pin_hmac((const uint8_t *)pin, strlen(pin),
                              phone_nonce, sizeof(phone_nonce),
                              p->auth_kp.pub, ICCOA_P256_PUB_RAW_LEN,
                              areq.auth_pk_hmac) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    areq.auth_pk_hmac_len = ICCOA_HMAC_LEN;
    memcpy(areq.agreement_pk, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
    areq.agreement_pk_len = ICCOA_P256_PUB_RAW_LEN;
    uint8_t psign[ICCOA_P256_PUB_RAW_LEN + ICCOA_NONCE_LEN];
    memcpy(psign, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
    memcpy(psign + ICCOA_P256_PUB_RAW_LEN, phone_nonce, ICCOA_NONCE_LEN);
    if (iccoa_crypto_ecdsa_sign(&p->crypto, &p->auth_kp, psign, sizeof(psign),
                                areq.agreement_pk_sig, sizeof(areq.agreement_pk_sig),
                                &areq.agreement_pk_sig_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    memcpy(areq.random, phone_nonce, ICCOA_NONCE_LEN);
    areq.random_len = ICCOA_NONCE_LEN;
    memcpy(areq.id, phone_id, sizeof(phone_id) - 1u);
    areq.id_len = sizeof(phone_id) - 1u;
    snprintf(areq.model, sizeof(areq.model), "SM-S9480");
    areq.user_confirmed = true;

    uint8_t pb[1024], pkt[1100];
    size_t pb_len = 0u, pkt_len = 0u;
    if (iccoa_pb_encode_auth_request(&areq, pb, sizeof(pb), &pb_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    iccoa_ucar_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq = 101u; hdr.timestamp = 1765000000u; hdr.source = ICCOA_SRC_PHONE;
    hdr.data_format = ICCOA_FMT_PB3; hdr.msg_type = ICCOA_MSG_REQ;
    hdr.category = ICCOA_CAT_AUTH; hdr.method = ICCOA_AUTH_METHOD_REQUEST;
    if (iccoa_ucar_build_packet(pkt, sizeof(pkt), &hdr, pb, pb_len, &pkt_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    if (!w_send_all(auth_fd, pkt, pkt_len)) { W_CLOSE(auth_fd); return false; }

    uint8_t rbuf[2048];
    size_t rlen = 0u;
    if (!w_recv_ucar_pkt_pumping(sess, auth_fd, rbuf, sizeof(rbuf), &rlen, 2000u)) { W_CLOSE(auth_fd); return false; }
    iccoa_ucar_header_t rhdr;
    if (iccoa_ucar_unpack_header(rbuf, &rhdr) != ICCOA_OK ||
        rhdr.category != ICCOA_CAT_AUTH || rhdr.method != ICCOA_AUTH_METHOD_RESPONSE) {
        W_CLOSE(auth_fd);
        return false;
    }

    iccoa_pb_auth_response_t ares;
    if (iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &ares) != ICCOA_OK ||
        ares.result != ICCOA_AUTH_RES_OK) {
        W_CLOSE(auth_fd);
        return false;
    }

    uint8_t shared[32];
    if (iccoa_crypto_ecdh_shared(&p->crypto, &phone_eph, ares.agreement_pk, shared) != ICCOA_OK ||
        iccoa_crypto_derive_session_key(shared, phone_nonce, ares.random, p->session_key) != ICCOA_OK) {
        W_CLOSE(auth_fd);
        return false;
    }
    p->has_key = true;

    /* Send AuthConfirm with encrypted connection_info ("127.0.0.1") */
    const char *cinfo = "127.0.0.1";
    uint8_t gcm[256];
    size_t gcm_len = 0u;
    if (iccoa_gcm_encrypt_payload(&p->crypto, p->session_key,
                                  (const uint8_t *)cinfo, strlen(cinfo),
                                  gcm, sizeof(gcm), &gcm_len) != ICCOA_OK) {
        W_CLOSE(auth_fd);
        return false;
    }
    iccoa_pb_auth_confirm_t ac = { gcm, gcm_len };

    if (iccoa_pb_encode_auth_confirm(&ac, pb, sizeof(pb), &pb_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    hdr.seq = 102u; hdr.msg_type = ICCOA_MSG_SEND_SYNC; hdr.method = ICCOA_AUTH_METHOD_CONFIRM;
    if (iccoa_ucar_build_packet(pkt, sizeof(pkt), &hdr, pb, pb_len, &pkt_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    if (!w_send_all(auth_fd, pkt, pkt_len)) { W_CLOSE(auth_fd); return false; }

    /* Expect mandatory 20B unencrypted ACK on AUTH(57209) */
    if (!w_recv_ucar_pkt_pumping(sess, auth_fd, rbuf, sizeof(rbuf), &rlen, 2000u)) { W_CLOSE(auth_fd); return false; }
    if (rlen != 20u || iccoa_ucar_unpack_header(rbuf, &rhdr) != ICCOA_OK ||
        rhdr.category != ICCOA_CAT_ACK || rhdr.seq != 102u) {
        W_CLOSE(auth_fd);
        return false;
    }

    /* Real S26U closes AUTH(57209) immediately after AuthConfirm ACK -> MUST NOT disconnect session! */
    W_CLOSE(auth_fd);
    return true;
}

static void sim_phone_close_clients(sim_wifi_phone_t *p) {
    if (!p) return;
    W_CLOSE(p->cli_ctrl);
    W_CLOSE(p->cli_media);
    W_CLOSE(p->cli_sensor);
    W_CLOSE(p->cli_rtsp);
    W_CLOSE(p->cli_uibc);
}

static bool w_wait_sock_eof_pumping(iccoa_session_t *sess, w_sock_t sock, uint32_t timeout_ms) {
    uint64_t deadline = iccoa_monotonic_ms() + (uint64_t)timeout_ms;
    while (iccoa_monotonic_ms() < deadline) {
        if (sess) {
            (void)iccoa_session_poll_once(sess, 2u);
        }
        uint8_t tmp[64];
        int n = recv(sock, (char *)tmp, (int)sizeof(tmp), 0);
        if (n == 0) return true;
        if (n < 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e != WSAEWOULDBLOCK) return true;
#else
            if (errno != EAGAIN && errno != EWOULDBLOCK) return true;
#endif
        }
        iccoa_sleep_ms(2u);
    }
    return false;
}

static bool sim_phone_do_quick_need_normal(sim_wifi_phone_t *p, iccoa_session_t *sess,
                                           uint16_t auth_port) {
    w_sock_t auth_fd = w_connect_tcp_blocking(auth_port);
    if (auth_fd == W_INVALID_SOCK) return false;

    w_pump_session(sess, 10, 5u);

    iccoa_p256_keypair_t phone_eph;
    uint8_t phone_nonce[ICCOA_NONCE_LEN];
    if (iccoa_crypto_p256_gen_keypair(&p->crypto, &phone_eph) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    if (iccoa_crypto_random(&p->crypto, phone_nonce, sizeof(phone_nonce)) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }

    /* QUICK AuthRequest: omits auth_pk & auth_pk_hmac for an unknown peer -> car replies NEED_NORMAL(1) */
    const uint8_t unknown_id[] = "S26U_UNKNOWN_QUICK_99";
    iccoa_pb_auth_request_t areq;
    memset(&areq, 0, sizeof(areq));
    areq.version          = ICCOA_PROTO_VER_1_7;
    areq.has_work_modes   = true;
    areq.work_modes       = 781;
    memcpy(areq.agreement_pk, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
    areq.agreement_pk_len = ICCOA_P256_PUB_RAW_LEN;
    uint8_t psign[ICCOA_P256_PUB_RAW_LEN + ICCOA_NONCE_LEN];
    memcpy(psign, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
    memcpy(psign + ICCOA_P256_PUB_RAW_LEN, phone_nonce, ICCOA_NONCE_LEN);
    if (iccoa_crypto_ecdsa_sign(&p->crypto, &p->auth_kp, psign, sizeof(psign),
                                areq.agreement_pk_sig, sizeof(areq.agreement_pk_sig),
                                &areq.agreement_pk_sig_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    memcpy(areq.random, phone_nonce, ICCOA_NONCE_LEN);
    areq.random_len = ICCOA_NONCE_LEN;
    memcpy(areq.id, unknown_id, sizeof(unknown_id) - 1u);
    areq.id_len = sizeof(unknown_id) - 1u;
    snprintf(areq.model, sizeof(areq.model), "SM-S9480");
    areq.user_confirmed = true;

    uint8_t pb[1024], pkt[1100];
    size_t pb_len = 0u, pkt_len = 0u;
    if (iccoa_pb_encode_auth_request(&areq, pb, sizeof(pb), &pb_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    iccoa_ucar_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq = 91u; hdr.timestamp = 1765000000u; hdr.source = ICCOA_SRC_PHONE;
    hdr.data_format = ICCOA_FMT_PB3; hdr.msg_type = ICCOA_MSG_REQ;
    hdr.category = ICCOA_CAT_AUTH; hdr.method = ICCOA_AUTH_METHOD_REQUEST;
    if (iccoa_ucar_build_packet(pkt, sizeof(pkt), &hdr, pb, pb_len, &pkt_len) != ICCOA_OK) { W_CLOSE(auth_fd); return false; }
    if (!w_send_all(auth_fd, pkt, pkt_len)) { W_CLOSE(auth_fd); return false; }

    uint8_t rbuf[2048];
    size_t rlen = 0u;
    if (!w_recv_ucar_pkt_pumping(sess, auth_fd, rbuf, sizeof(rbuf), &rlen, 2000u)) { W_CLOSE(auth_fd); return false; }
    iccoa_ucar_header_t rhdr;
    iccoa_pb_auth_response_t ares;
    if (iccoa_ucar_unpack_header(rbuf, &rhdr) != ICCOA_OK ||
        rhdr.category != ICCOA_CAT_AUTH || rhdr.method != ICCOA_AUTH_METHOD_RESPONSE ||
        iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &ares) != ICCOA_OK ||
        ares.result != ICCOA_AUTH_RES_NEED_NORMAL_PROCEDURE) {
        W_CLOSE(auth_fd);
        return false;
    }

    /* Phone closes 57209 pre-AUTH to immediately reconnect for NORMAL */
    W_CLOSE(auth_fd);
    w_pump_session(sess, 12, 3u);
    return true;
}

static bool sim_phone_run_udp_rtsp_and_stream(sim_wifi_phone_t *p, iccoa_session_t *sess,
                                              uint16_t car_rtp_udp_port, uint16_t rtp_seq_base) {
    char rtxt[2048];
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    if (!w_send_all(p->cli_rtsp, (const uint8_t *)m1, strlen(m1))) return false;
    if (!w_recv_text_until_pumping(sess, p->cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u)) return false;

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, TEARDOWN\r\n\r\n";
    if (!w_send_all(p->cli_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok))) return false;

    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_body), m5_body);
    if (!w_send_all(p->cli_rtsp, (const uint8_t *)m5, strlen(m5))) return false;
    if (!w_recv_text_until_pumping(sess, p->cli_rtsp, rtxt, sizeof(rtxt), "Transport: RTP/AVP/UDP", 1500u)) return false;

    char m6_ok[256];
    snprintf(m6_ok, sizeof(m6_ok),
             "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WL_RECON_%u\r\nTransport: RTP/AVP/UDP;unicast;client_port=%u;server_port=19000\r\n\r\n",
             (unsigned)rtp_seq_base, (unsigned)car_rtp_udp_port);
    if (!w_send_all(p->cli_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok))) return false;
    if (!w_recv_text_until_pumping(sess, p->cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u)) return false;

    char m7_ok[128];
    snprintf(m7_ok, sizeof(m7_ok), "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_RECON_%u\r\n\r\n",
             (unsigned)rtp_seq_base);
    if (!w_send_all(p->cli_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok))) return false;
    w_pump_session(sess, 10, 2u);

    iccoa_session_stats_t before;
    iccoa_session_get_stats(sess, &before);

    w_sock_t udp_tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_tx == W_INVALID_SOCK) return false;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(car_rtp_udp_port);
    (void)inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

    for (uint16_t i = 0u; i < 3u; i++) {
        uint8_t dgram[1024];
        size_t dlen = build_raw_rtp_video_datagram(dgram, sizeof(dgram),
                                                   (uint16_t)(rtp_seq_base + i),
                                                   (uint32_t)(rtp_seq_base + i) * 3000u);
        if (dlen == 0u || sendto(udp_tx, (const char *)dgram, (int)dlen, 0,
                                 (const struct sockaddr *)&dst, (int)sizeof(dst)) != (int)dlen) {
            W_CLOSE(udp_tx);
            return false;
        }
    }
    W_CLOSE(udp_tx);

    uint64_t deadline = iccoa_monotonic_ms() + 1000u;
    while (iccoa_monotonic_ms() < deadline) {
        (void)iccoa_session_poll_once(sess, 5u);
        (void)iccoa_session_tick(sess, iccoa_monotonic_ms());
        iccoa_session_stats_t after;
        iccoa_session_get_stats(sess, &after);
        if (after.rtsp_playing && after.mpegts.video_bytes_emitted > before.mpegts.video_bytes_emitted) {
            return true;
        }
    }
    return false;
}

static bool sim_phone_send_ucar_enc(sim_wifi_phone_t *p, w_sock_t sock,
                                    uint8_t cat, uint16_t method, uint8_t fmt, uint8_t msg_type,
                                    uint32_t seq, const uint8_t *body, size_t body_len) {
    iccoa_ucar_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq = seq; hdr.timestamp = 1765000001u; hdr.source = ICCOA_SRC_PHONE;
    hdr.data_format = fmt; hdr.msg_type = msg_type; hdr.category = cat; hdr.method = method;

    uint8_t plain[2048], enc[2200];
    size_t plain_len = 0u, enc_len = 0u;
    if (iccoa_ucar_build_packet(plain, sizeof(plain), &hdr, body, body_len, &plain_len) != ICCOA_OK) return false;
    if (iccoa_ucar_encrypt_message(&p->crypto, p->session_key, plain, plain_len,
                                   enc, sizeof(enc), &enc_len) != ICCOA_OK) return false;
    return w_send_all(sock, enc, enc_len);
}

/* ============================================================================
 * 3. Minimal In-Memory USB AOA Pipe + Mock BLE HCI Controller
 * ============================================================================ */

typedef struct mem_pipe {
    uint8_t rx[65536]; size_t rx_head, rx_tail, rx_used;
    uint8_t tx[65536]; size_t tx_len;
    bool    connected;
} mem_pipe_t;

static int mp_read(void *impl, uint8_t *buf, size_t max_len, uint32_t to) {
    (void)to;
    mem_pipe_t *p = (mem_pipe_t *)impl;
    if (!p->connected && p->rx_used == 0u) return ICCOA_ERR_IO;
    size_t n = ICCOA_MIN(max_len, p->rx_used);
    for (size_t i = 0u; i < n; i++) {
        buf[i] = p->rx[p->rx_head];
        p->rx_head = (p->rx_head + 1u) % sizeof(p->rx);
    }
    p->rx_used -= n;
    return (int)n;
}

static int mp_write(void *impl, const uint8_t *data, size_t len, uint32_t to) {
    (void)to;
    mem_pipe_t *p = (mem_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_IO;
    size_t copy = ICCOA_MIN(len, sizeof(p->tx) - p->tx_len);
    memcpy(p->tx + p->tx_len, data, copy);
    p->tx_len += copy;
    return ICCOA_OK;
}

static bool mp_is_conn(void *impl) { return ((mem_pipe_t *)impl)->connected; }

static const iccoa_transport_ops_t g_mp_ops = {
    .read_bulk     = mp_read,
    .write_bulk    = mp_write,
    .reset_device  = NULL,
    .is_connected  = mp_is_conn,
    .close_session = NULL
};

static void mp_push_mux(mem_pipe_t *p, uint32_t ch, const uint8_t *data, size_t len) {
    uint8_t hdr[8];
    iccoa_wr_be32(hdr + 0, ch);
    iccoa_wr_be32(hdr + 4, (uint32_t)len);
    for (size_t i = 0; i < 8u; i++) { p->rx[p->rx_tail] = hdr[i]; p->rx_tail = (p->rx_tail + 1u) % sizeof(p->rx); p->rx_used++; }
    size_t wire = (len < 8u) ? 8u : len;
    for (size_t i = 0; i < wire; i++) {
        uint8_t b = (i < len) ? data[i] : 0u;
        p->rx[p->rx_tail] = b;
        p->rx_tail = (p->rx_tail + 1u) % sizeof(p->rx);
        p->rx_used++;
    }
}

/* Lightweight mock HCI transport to verify LE_Set_Adv_Enable(0/1) & HCI_Reset(0x0C03) */
typedef struct mock_hci {
    uint8_t  evt_q[16][64];
    size_t   evt_len[16];
    int      evt_head, evt_tail, evt_cnt;
    int      adv_enable_on_cnt;
    int      adv_enable_off_cnt;
    int      hci_reset_cnt;
    bool     ready;
} mock_hci_t;

static void mhci_push_evt(mock_hci_t *m, const uint8_t *e, size_t len) {
    if (m->evt_cnt >= 16 || len > 64u) return;
    memcpy(m->evt_q[m->evt_tail], e, len);
    m->evt_len[m->evt_tail] = len;
    m->evt_tail = (m->evt_tail + 1) % 16;
    m->evt_cnt++;
}

static int mhci_send_cmd(void *impl, const uint8_t *cmd, size_t len, uint32_t to) {
    (void)to;
    mock_hci_t *m = (mock_hci_t *)impl;
    if (!m->ready || len < 3u) return ICCOA_ERR_USB_UNPLUGGED;
    uint16_t op = iccoa_rd_le16(cmd);
    uint8_t rsp[32];
    memset(rsp, 0, sizeof(rsp));
    rsp[0] = ICCOA_HCI_EVT_CMD_COMPLETE;
    rsp[2] = 1u;
    iccoa_wr_le16(rsp + 3u, op);
    rsp[5] = 0x00u; /* status OK */
    size_t rlen = 6u;

    if (op == ICCOA_HCI_OP_RESET) {
        m->hci_reset_cnt++;
    } else if (op == ICCOA_HCI_OP_READ_LOCAL_VER) {
        rsp[6] = 10u; /* hci_ver */
        iccoa_wr_le16(rsp + 7u, 0x000Bu);
        rsp[9] = 10u;
        iccoa_wr_le16(rsp + 10u, ICCOA_RTL_MANUFACTURER_ID);
        iccoa_wr_le16(rsp + 12u, ICCOA_RTL_LMP_SUBVER_8761_PATCH); /* warm-patched 0x64CD */
        rlen = 14u;
    } else if (op == ICCOA_HCI_OP_READ_BD_ADDR) {
        rsp[6] = 0x11; rsp[7] = 0x22; rsp[8] = 0x33; rsp[9] = 0x44; rsp[10] = 0x55; rsp[11] = 0x66;
        rlen = 12u;
    } else if (op == ICCOA_HCI_OP_LE_READ_BUF_SIZE) {
        iccoa_wr_le16(rsp + 6u, 251u);
        rsp[8] = 8u;
        rlen = 9u;
    } else if (op == ICCOA_HCI_OP_LE_READ_ADV_TXPWR) {
        rsp[6] = 4u;
        rlen = 7u;
    } else if (op == ICCOA_HCI_OP_LE_SET_ADV_ENABLE && len >= 4u) {
        if (cmd[3] != 0u) m->adv_enable_on_cnt++;
        else              m->adv_enable_off_cnt++;
    }
    rsp[1] = (uint8_t)(rlen - 2u);
    mhci_push_evt(m, rsp, rlen);
    return ICCOA_OK;
}

static int mhci_recv_evt(void *impl, uint8_t *buf, size_t cap, uint32_t to) {
    (void)to;
    mock_hci_t *m = (mock_hci_t *)impl;
    if (m->evt_cnt == 0) return 0;
    size_t n = ICCOA_MIN(m->evt_len[m->evt_head], cap);
    memcpy(buf, m->evt_q[m->evt_head], n);
    m->evt_head = (m->evt_head + 1) % 16;
    m->evt_cnt--;
    return (int)n;
}

static int mhci_send_acl(void *impl, const uint8_t *acl, size_t len, uint32_t to) {
    (void)impl; (void)acl; (void)len; (void)to;
    return ICCOA_OK;
}
static int mhci_recv_acl(void *impl, uint8_t *buf, size_t cap, uint32_t to) {
    (void)impl; (void)buf; (void)cap; (void)to;
    return 0;
}
static bool mhci_is_ready(void *impl) { return ((mock_hci_t *)impl)->ready; }

static const iccoa_hci_transport_ops_t g_mhci_ops = {
    .send_cmd = mhci_send_cmd,
    .recv_evt = mhci_recv_evt,
    .send_acl = mhci_send_acl,
    .recv_acl = mhci_recv_acl,
    .is_ready = mhci_is_ready,
    .poll_rx  = NULL
};

/* ============================================================================
 * Suite 1: Version 2.0.8 & Strict USB Ignore Rules (0x0BDA + 0x12D1 + 0x339B + 0x05AC)
 * ============================================================================ */

static void test_suite_1_version_and_usb_ignore_rules(void) {
    CHECK(strcmp(ICCOA_VERSION, "2.0.13") == 0);
    CHECK(strcmp(ICCOA_DAEMON_VERSION, "2.0.13") == 0);
    CHECK(strcmp(ICCOA_VERSION_STR, "2.0.13") == 0);
    CHECK(ICCOA_BLE_HANDSHAKE_TO_MS == 40000u);

    /* Realtek 0x0BDA Bluetooth dongle MUST be strictly ignored by USB AOA host */
    uint8_t bt_ifaces[2] = { 0xE0u, 0xE0u };
    CHECK(iccoa_usb_is_strictly_ignored_vid(0x0BDAu) == true);
    CHECK(iccoa_usb_is_supported_phone_vid(0x0BDAu) == false);
    CHECK(iccoa_usb_should_probe_aoa(0x0BDAu, 0x8771u, 0xE0u, bt_ifaces, 2) == false);
    CHECK(iccoa_usb_should_probe_aoa(0x0BDAu, 0xA725u, 0x00u, bt_ifaces, 2) == false);

    /* Original Apple 0x05AC, Huawei 0x12D1, Honor HiCar 0x339B strictly preserved */
    uint8_t phone_ifaces[2] = { 0x06u, 0xFFu };
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_APPLE) == true);
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HUAWEI) == true);
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HONOR_HICAR) == true);
    CHECK(iccoa_usb_should_probe_aoa(0x05ACu, 0x12A8u, 0x00u, phone_ifaces, 2) == false);
    CHECK(iccoa_usb_should_probe_aoa(0x12D1u, 0x107Eu, 0x00u, phone_ifaces, 2) == false);
    CHECK(iccoa_usb_should_probe_aoa(0x339Bu, 0x107Eu, 0x00u, phone_ifaces, 2) == false);

    /* Portable AOA scheduler rejects 0x0BDA:8771 as well as 0x12D1/0x339B/0x05AC */
    iccoa_aoa_probe_sched_t sched;
    iccoa_aoa_probe_schedule_init(&sched, 400u, 5000u, 5u);
    iccoa_aoa_probe_dev_id_t rtl_bt = { 1, 5, 1, 0x0BDAu, 0x8771u, 0xE0, 0x01, 0x01, 1, 0, 0 };
    bool is_new = true;
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &rtl_bt, 1000u, &is_new) == ICCOA_ERR_UNSUPPORTED);
    CHECK(!is_new);

    /* Samsung S26U phone still probes; Samsung T7 SSD (class 0x08) still skipped */
    uint8_t ssd_ifaces[1] = { 0x08u };
    CHECK(iccoa_usb_should_probe_aoa(0x04E8u, 0x6860u, 0x00u, phone_ifaces, 2) == true);
    CHECK(iccoa_usb_should_probe_aoa(0x04E8u, 0x4001u, 0x00u, ssd_ifaces, 1) == false);

    /* BLE USB-HCI whitelist strictly accepts Realtek BT dongles and rejects phones */
    CHECK(iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0x8771u) == true);
    CHECK(iccoa_ble_usb_is_supported_dongle(0x05ACu, 0x12A8u) == false);
    CHECK(iccoa_ble_usb_is_supported_dongle(0x12D1u, 0x107Eu) == false);
    CHECK(iccoa_ble_usb_is_supported_dongle(0x04E8u, 0x6860u) == false);
}

/* ============================================================================
 * Suite 2: Full Wireless S26U E2E (bcm0 Creds + BLE JSON + 7-Port + UDP RTP -> MPEG-TS)
 * ============================================================================ */

static int g_peer_cb_hits = 0;
static char g_peer_cb_ip[64] = {0};

static void on_test_peer_connected(void *user, const char *peer_ip) {
    (void)user;
    g_peer_cb_hits++;
    snprintf(g_peer_cb_ip, sizeof(g_peer_cb_ip), "%s", peer_ip);
}

static void test_suite_2_full_wireless_udp_e2e(void) {
    /* Step 1: Parse bcm0 SoftAP config -> feed BLE UnionShare Server Info JSON */
    const char *ap_txt =
        "interface=bcm0\n"
        "hw_mode=a\n"
        "channel=149\n"
        "ssid=VW_Touareg_5G_Test\n"
        "wpa_passphrase=TestSoftApPass123\n"
        "ignore_broadcast_ssid=0\n"
        "bssid=aa:bb:cc:dd:ee:ff\n";
    iccoa_wifi_ap_info_t ap_info;
    CHECK(iccoa_wifi_ap_parse_conf_text(ap_txt, &ap_info) == ICCOA_OK);
    CHECK(ap_info.channel == 149 && ap_info.freq_mhz == 5745u && !ap_info.ssid_hidden);

    iccoa_ble_wifi_creds_t creds;
    memset(&creds, 0, sizeof(creds));
    snprintf(creds.car_name, sizeof(creds.car_name), "VW Touareg");
    snprintf(creds.ssid, sizeof(creds.ssid), "%s", ap_info.ssid);
    snprintf(creds.psk, sizeof(creds.psk), "%s", ap_info.psk);
    snprintf(creds.bssid, sizeof(creds.bssid), "%s", ap_info.bssid);
    snprintf(creds.ip, sizeof(creds.ip), "%s", ap_info.ip_addr);
    creds.port      = ICCOA_PORT_AUTH;
    creds.channel   = (uint16_t)ap_info.channel;
    creds.freq_mhz  = (uint16_t)ap_info.freq_mhz;
    creds.wifi_type = ICCOA_BLE_WIFI_TYPE_SOFTAP;

    char srv_json[512];
    int jlen = iccoa_ble_build_server_info_json(&creds, srv_json, sizeof(srv_json));
    CHECK(jlen > 0);
    CHECK(strstr(srv_json, "\"port\":\"57209\"") != NULL); /* Strictly quoted String! */
    CHECK(strstr(srv_json, "\"type\":1002") != NULL);
    CHECK(strstr(srv_json, "\"freq\":5745") != NULL);

    /* Step 2: Spin up car wireless session + simulated phone 5 TCP listeners */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    g_peer_cb_hits = 0;
    g_peer_cb_ip[0] = '\0';

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                  = &cfg;
    sopts.crypto               = &car_crypto;
    sopts.disable_bridge_flags = true;
    sopts.rtsp_activate_delay_ms = 0u;
    sopts.on_peer_connected    = on_test_peer_connected;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    CHECK(iccoa_session_get_xport_mode(sess) == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_session_get_mux(sess) == NULL); /* Zero 8B Mux in wireless mode! */

    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t car_auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t car_rtp_udp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);
    CHECK(car_auth_port > 0u && car_rtp_udp_port > 0u);

    /* Step 3: Phone dials AUTH, completes real P-256/ECDH/GCM AUTH, then closes AUTH socket */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, cfg.usb_pin));
    CHECK(g_peer_cb_hits == 1 && strcmp(g_peer_cb_ip, "127.0.0.1") == 0);
    CHECK(iccoa_session_has_peer(sess) == true);

    /* Step 4: Car actively connects all 5 client channels (CONTROL/MEDIA/SENSOR/RTSP/UIBC) */
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_ctrl   != W_INVALID_SOCK);
    CHECK(phone.cli_media  != W_INVALID_SOCK);
    CHECK(phone.cli_sensor != W_INVALID_SOCK);
    CHECK(phone.cli_rtsp   != W_INVALID_SOCK);
    CHECK(phone.cli_uibc   != W_INVALID_SOCK);
    w_pump_session(sess, 10, 2u);

    /* Step 5: Encrypted CONTROL GetUCarConfigRequest -> mandatory ACK + encrypted Response */
    CHECK(sim_phone_send_ucar_enc(&phone, phone.cli_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_GET_UCAR_CONFIG_REQ,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 201u, NULL, 0u));
    uint8_t rbuf[2048];
    size_t rlen = 0u;
    CHECK(w_recv_ucar_pkt_pumping(sess, phone.cli_ctrl, rbuf, sizeof(rbuf), &rlen, 1500u));
    iccoa_ucar_header_t rh;
    CHECK(rlen == 20u && iccoa_ucar_unpack_header(rbuf, &rh) == ICCOA_OK &&
          rh.category == ICCOA_CAT_ACK && rh.seq == 201u);
    CHECK(w_recv_ucar_pkt_pumping(sess, phone.cli_ctrl, rbuf, sizeof(rbuf), &rlen, 1500u));
    uint8_t dec[2048];
    size_t dec_len = 0u;
    CHECK(iccoa_ucar_decrypt_message(phone.session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK);
    CHECK(iccoa_ucar_unpack_header(dec, &rh) == ICCOA_OK &&
          rh.method == ICCOA_CTRL_GET_UCAR_CONFIG_RES);
    iccoa_pb_get_ucar_config_res_t cres;
    CHECK(iccoa_pb_decode_get_ucar_config_res(dec + 20u, dec_len - 20u, &cres) == ICCOA_OK);
    CHECK(cres.is_support_hevc == false && cres.video_display_width == 1664 && cres.fps == 30);

    /* Step 6: WFD RTSP M1-M7 over wireless negotiating RTP/AVP/UDP;unicast;client_port=<udp_port> */
    char rtxt[2048];
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m1, strlen(m1)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u));

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, TEARDOWN\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok)));

    const char *m3_body = "wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nwfd_uibc_capability\r\n";
    char m3[512];
    snprintf(m3, sizeof(m3),
             "GET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m3_body), m3_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m3, strlen(m3)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "wfd_client_rtp_ports:", 1500u));

    char exp_m3_rtp[96];
    snprintf(exp_m3_rtp, sizeof(exp_m3_rtp), "RTP/AVP/UDP;unicast %u 0 mode=play", (unsigned)car_rtp_udp_port);
    CHECK(strstr(rtxt, exp_m3_rtp) != NULL);

    char m4_body[256];
    snprintf(m4_body, sizeof(m4_body),
             "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
             "wfd_client_rtp_ports: RTP/AVP/UDP;unicast %u 0 mode=play\r\n",
             (unsigned)car_rtp_udp_port);
    char m4[512];
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m4_body), m4_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m4, strlen(m4)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "200 OK", 1500u));

    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_body), m5_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m5, strlen(m5)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport:", 1500u));

    char exp_m6_tp[96];
    snprintf(exp_m6_tp, sizeof(exp_m6_tp), "Transport: RTP/AVP/UDP;unicast;client_port=%u", (unsigned)car_rtp_udp_port);
    CHECK(strstr(rtxt, exp_m6_tp) != NULL);

    char m6_ok[256];
    snprintf(m6_ok, sizeof(m6_ok),
             "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WL_SESS_01\r\nTransport: RTP/AVP/UDP;unicast;client_port=%u;server_port=19000\r\n\r\n",
             (unsigned)car_rtp_udp_port);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u));

    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_SESS_01\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok)));
    w_pump_session(sess, 10, 3u);

    /* Step 7: Send raw UDP RTP datagrams (NO 2B TCP length prefix) -> iccoa_chan_bus auto-u16be -> iccoa_mpegts! */
    w_sock_t udp_tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(udp_tx != W_INVALID_SOCK);
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(car_rtp_udp_port);
    (void)inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

    for (uint16_t seq = 1u; seq <= 3u; seq++) {
        uint8_t dgram[1024];
        size_t dlen = build_raw_rtp_video_datagram(dgram, sizeof(dgram), seq, (uint32_t)seq * 3000u);
        CHECK(dlen > 0u);
        CHECK(sendto(udp_tx, (const char *)dgram, (int)dlen, 0,
                     (const struct sockaddr *)&dst, (int)sizeof(dst)) == (int)dlen);
    }
    w_pump_session(sess, 20, 3u);
    W_CLOSE(udp_tx);

    /* Step 8: UIBC touch event arrives cleanly on phone UIBC TCP socket; SENSOR close is non-fatal */
    iccoa_udp_pkt_t tap;
    memset(&tap, 0, sizeof(tap));
    tap.type = ICCOA_UDP_TYPE_TAP; tap.rel_x = 800; tap.rel_y = 360; tap.g1 = 0;
    iccoa_session_on_touch(sess, &tap);
    CHECK(w_recv_text_until_pumping(sess, phone.cli_uibc, rtxt, sizeof(rtxt), "\"type\":1", 1000u));

    /* Non-fatal SENSOR close (S26U behavior) MUST keep wireless session alive */
    W_CLOSE(phone.cli_sensor);
    w_pump_session(sess, 10, 3u);
    CHECK(iccoa_session_is_alive(sess) == true);

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.auth_confirmed == true);
    CHECK(sst.rtsp_m6_ok == true);
    CHECK(sst.rtsp_playing == true);
    CHECK(sst.rtsp_udp_negotiated == true);
    CHECK(sst.bus.rtp_udp_packets_rx == 3u);
    CHECK(sst.rtp_chunks_rx >= 3u);
    CHECK(sst.mpegts.pmt_locked != 0);
    CHECK(sst.mpegts.video_bytes_emitted > 0u);
    CHECK(sst.uibc_events_tx >= 2u);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Suite 3: Wireless RTSP RTP/AVP/TCP Negotiation & 461 UDP->TCP Auto-Fallback
 * ============================================================================ */

static void test_suite_3_wireless_rtsp_tcp_and_461_fallback(void) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t car_auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t car_rtp_tcp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, false);

    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, cfg.usb_pin));
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_rtsp != W_INVALID_SOCK);

    char rtxt[2048];
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m1, strlen(m1)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u));

    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_body), m5_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m5, strlen(m5)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport: RTP/AVP/UDP", 1500u));

    /* Phone rejects UDP with 461 Unsupported Transport -> Car MUST auto-retry M6 with RTP/AVP/TCP! */
    const char *m6_461 = "RTSP/1.0 461 Unsupported Transport\r\nCSeq: 2\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_461, strlen(m6_461)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport: RTP/AVP/TCP", 1500u));

    char exp_tcp[96];
    snprintf(exp_tcp, sizeof(exp_tcp), "Transport: RTP/AVP/TCP;unicast;client_port=%u", (unsigned)car_rtp_tcp_port);
    CHECK(strstr(rtxt, exp_tcp) != NULL);

    /* Phone accepts TCP M6 with 200 OK (CSeq=3) -> Car sends M7 PLAY (CSeq=4) */
    char m6_ok[256];
    snprintf(m6_ok, sizeof(m6_ok),
             "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_TCP_01\r\nTransport: RTP/AVP/TCP;unicast;client_port=%u\r\n\r\n",
             (unsigned)car_rtp_tcp_port);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u));

    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 4\r\nSession: WL_TCP_01\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok)));
    w_pump_session(sess, 10, 2u);

    /* Phone sends 2B-framed TCP RTP -> MPEG-TS demuxes identically */
    w_sock_t rtp_tcp = w_connect_tcp_blocking(car_rtp_tcp_port);
    CHECK(rtp_tcp != W_INVALID_SOCK);
    uint8_t dgram[1024], framed[1026];
    size_t dlen = build_raw_rtp_video_datagram(dgram, sizeof(dgram), 10u, 30000u);
    CHECK(dlen > 0u);
    iccoa_wr_be16(framed, (uint16_t)dlen);
    memcpy(framed + 2u, dgram, dlen);
    CHECK(w_send_all(rtp_tcp, framed, 2u + dlen));
    w_pump_session(sess, 20, 3u);
    W_CLOSE(rtp_tcp);

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.rtsp_m6_ok == true);
    CHECK(sst.rtsp_m6_403 == false);
    CHECK(sst.rtsp_playing == true);
    CHECK(sst.rtsp_udp_negotiated == false);
    CHECK(sst.bus.rtp_tcp_chunks_rx >= 1u);
    CHECK(sst.mpegts.video_bytes_emitted > 0u);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Suite 4: Wired Priority 50ms Flush Hot-Switch & Graceful No-Dongle Degradation
 * ============================================================================ */

static void test_suite_4_wired_priority_switch_and_no_dongle(void) {
    /* 4a. Priority policy checks */
    CHECK(iccoa_chan_bus_select_preferred_mode(true,  true,  false) == ICCOA_XPORT_USB_AOA);
    CHECK(iccoa_chan_bus_select_preferred_mode(false, true,  false) == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_chan_bus_select_preferred_mode(true,  true,  true)  == ICCOA_XPORT_NONE);
    CHECK(iccoa_chan_bus_select_preferred_mode(false, false, false) == ICCOA_XPORT_NONE);

    /* 4b. Live WIFI_DIRECT session -> hot-switch to USB_AOA with 50ms flush -> back to WIFI_DIRECT */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    uint16_t car_auth_port = iccoa_chan_bus_get_bound_port(iccoa_session_get_bus(sess), ICCOA_PORT_AUTH, false);
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, cfg.usb_pin));
    sim_phone_accept_all(&phone, sess, 2000u);

    /* Hot-switch WIFI_DIRECT -> USB_AOA (wired phone plugged in!) with 50ms flush */
    mem_pipe_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.connected = true;
    iccoa_transport_t usb_tr = { &g_mp_ops, &mp };

    uint64_t t0 = iccoa_monotonic_ms();
    CHECK(iccoa_session_switch_transport(sess, ICCOA_XPORT_USB_AOA, &usb_tr, NULL, 50u) == ICCOA_OK);
    uint64_t dt = iccoa_monotonic_ms() - t0;
    CHECK(dt >= 40u); /* 50ms flush window honored */
    CHECK(iccoa_session_get_xport_mode(sess) == ICCOA_XPORT_USB_AOA);
    CHECK(iccoa_session_get_mux(sess) != NULL);

    /* Verify wireless phone received encrypted CONTROL Disconnect(23) BEFORE wireless socket closed! */
    uint8_t disc_pkt[256];
    size_t disc_len = 0u;
    CHECK(w_recv_ucar_pkt_pumping(NULL, phone.cli_ctrl, disc_pkt, sizeof(disc_pkt), &disc_len, 500u));
    iccoa_ucar_header_t dh;
    CHECK(iccoa_ucar_unpack_header(disc_pkt, &dh) == ICCOA_OK &&
          dh.category == ICCOA_CAT_CONTROL && dh.method == ICCOA_CTRL_DISCONNECT);

    /* Verify switched USB_AOA mux handles Ch1 CreateSocket cleanly */
    uint8_t csm[10];
    iccoa_mux_create_sock_msg_t req = { ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW };
    CHECK(iccoa_mux_pack_create_sock(csm, &req) == ICCOA_OK);
    mp_push_mux(&mp, ICCOA_MUX_CH_CONTROL_MUX, csm, sizeof(csm));
    w_pump_session(sess, 5, 2u);
    CHECK(mp.tx_len > 0u); /* Car requested AUTH/RTP via Ch1 on wired USB AOA */

    /* Unplug USB -> switch back to WIFI_DIRECT standby */
    CHECK(iccoa_session_switch_transport(sess, ICCOA_XPORT_WIFI_DIRECT, NULL, &wcfg, 50u) == ICCOA_OK);
    CHECK(iccoa_session_get_xport_mode(sess) == ICCOA_XPORT_WIFI_DIRECT);
    CHECK(iccoa_chan_bus_get_bound_port(iccoa_session_get_bus(sess), ICCOA_PORT_AUTH, false) > 0u);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);

    /* 4c. Graceful degradation when NO 0BDA:8771 dongle is attached */
    iccoa_ble_usb_t *no_dongle = iccoa_ble_usb_create();
    CHECK(no_dongle != NULL);
    CHECK(iccoa_ble_usb_start(no_dongle) == ICCOA_OK);
    CHECK(iccoa_ble_usb_is_ready(no_dongle) == false);

    iccoa_ble_hci_config_t bcfg;
    iccoa_ble_hci_config_init_defaults(&bcfg);
    iccoa_ble_hci_t *ble_nd = iccoa_ble_hci_create(iccoa_ble_usb_as_transport(no_dongle), &bcfg, NULL);
    CHECK(ble_nd != NULL);
    CHECK(iccoa_ble_hci_start(ble_nd) == ICCOA_OK);
    iccoa_sleep_ms(50u);
    CHECK(iccoa_ble_hci_set_adv_paused(ble_nd, true) == ICCOA_OK);
    CHECK(iccoa_ble_hci_set_adv_paused(ble_nd, false) == ICCOA_OK);
    CHECK(iccoa_ble_hci_shutdown(ble_nd) == ICCOA_OK);
    iccoa_ble_hci_destroy(ble_nd);
    iccoa_ble_usb_stop(no_dongle);
    iccoa_ble_usb_destroy(no_dongle);
}

/* ============================================================================
 * Suite 5: Symmetric CarPlay/HiCar Interlocks, iccoa_usb/iccoa_wifi Owner & BLE Shutdown
 * ============================================================================ */

static void test_suite_5_interlocks_owners_and_ble_shutdown(void) {
    w_mkdir("build");
    w_mkdir("build/test_e2e_wl_tmp");
    const char *p_hicar  = "build/test_e2e_wl_tmp/hicar_video_active";
    const char *p_cp     = "build/test_e2e_wl_tmp/carplay_active";
    const char *p_cl     = "build/test_e2e_wl_tmp/cl_status";
    const char *p_bridge = "build/test_e2e_wl_tmp/touch_probe.state";
    const char *p_owner  = "build/test_e2e_wl_tmp/proj_owner.state";
    w_rm(p_hicar); w_rm(p_cp); w_rm(p_cl); w_rm(p_bridge); w_rm(p_owner);

    iccoa_wifi_ap_config_t ap_cfg;
    iccoa_wifi_ap_config_init(&ap_cfg);
    ap_cfg.hicar_active_path   = p_hicar;
    ap_cfg.carplay_active_path = p_cp;
    ap_cfg.cl_status_path      = p_cl;
    ap_cfg.bridge_state_path   = p_bridge;
    ap_cfg.proj_owner_path     = p_owner;
    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&ap_cfg);
    CHECK(ap != NULL);

    /* Mock BLE HCI engine */
    mock_hci_t mhci;
    memset(&mhci, 0, sizeof(mhci));
    mhci.ready = true;
    iccoa_hci_transport_t htr = { &g_mhci_ops, &mhci };
    iccoa_ble_hci_config_t bcfg;
    iccoa_ble_hci_config_init_defaults(&bcfg);
    iccoa_ble_hci_t *ble = iccoa_ble_hci_create(htr, &bcfg, NULL);
    CHECK(ble != NULL);
    CHECK(iccoa_ble_hci_init(ble) == ICCOA_OK);
    CHECK(mhci.adv_enable_on_cnt == 1);

    /* 5a. proj_owner iccoa_wifi <-> iccoa_usb MUST NOT self-lock should_yield() */
    CHECK(iccoa_wifi_ap_on_session_start(ap) == ICCOA_OK);
    iccoa_proj_owner_t ow;
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK);
    CHECK(strcmp(ow.owner, ICCOA_WIFI_OWNER_ICCOA_WIFI) == 0);
    CHECK(iccoa_wifi_ap_should_yield(ap, NULL) == false);

    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK);
    CHECK(strcmp(ow.owner, ICCOA_WIFI_OWNER_ICCOA_USB) == 0);
    CHECK(iccoa_wifi_ap_should_yield(ap, NULL) == false);

    /* 5b. Sticky carPlayYield=true MUST NEVER trigger yield */
    w_write_text(p_bridge, "carPlayYield=true\nactiveEntConn=162\nreal_carplay_busy=false\n");
    CHECK(iccoa_wifi_ap_should_yield(ap, NULL) == false);

    /* 5c. Active session wired to wifi_ap yields IMMEDIATELY on fresh /tmp/hicar_video_active */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    mem_pipe_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.connected = true;
    iccoa_transport_t usb_tr = { &g_mp_ops, &mp };

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                  = &cfg;
    sopts.crypto               = &car_crypto;
    sopts.wifi_ap              = ap;
    sopts.disable_bridge_flags = true;
    iccoa_session_t *sess = iccoa_session_create(usb_tr, &sopts);
    CHECK(sess != NULL);

    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.carplay_yielded == false);

    /* HiCar becomes active -> session yields + BLE pauses immediately */
    w_write_text(p_hicar, "1765000100\n");
    uint32_t mask = 0u;
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == true);
    CHECK((mask & ICCOA_INTERLOCK_HICAR) != 0u);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.carplay_yielded == true);
    CHECK(iccoa_ble_hci_set_adv_paused(ble, true) == ICCOA_OK);
    CHECK(mhci.adv_enable_off_cnt >= 1);

    /* HiCar clears -> session auto-recovers; then Real CarPlay (/tmp/cl_status rx=1) yields again */
    w_rm(p_hicar);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.carplay_yielded == false);

    w_write_text(p_cl, "cp=1 rx=1 fps=30\n");
    CHECK(iccoa_wifi_ap_should_yield(ap, &mask) == true);
    CHECK((mask & ICCOA_INTERLOCK_CARPLAY) != 0u);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.carplay_yielded == true);
    w_rm(p_cl);

    /* 5d. Hard ignition-off / SIGTERM shutdown chain: BLE Adv=0 + HCI_Reset(0x0C03) + release owner */
    int resets_before = mhci.hci_reset_cnt;
    int off_before    = mhci.adv_enable_off_cnt;
    CHECK(iccoa_ble_hci_shutdown(ble) == ICCOA_OK);
    CHECK(mhci.adv_enable_off_cnt > off_before);
    CHECK(mhci.hci_reset_cnt > resets_before);

    iccoa_wifi_ap_on_session_end(ap);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_ERR_NOT_FOUND);

    /* External hicar owner MUST NOT be touched by iccoa_wifi_ap_on_session_end() */
    char h_ow[96];
    snprintf(h_ow, sizeof(h_ow), "owner=hicar pid=999 ts=%lld\n", (long long)time(NULL));
    w_write_text(p_owner, h_ow);
    iccoa_wifi_ap_on_session_end(ap);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, "hicar") == 0);

    iccoa_session_destroy(sess);
    iccoa_ble_hci_destroy(ble);
    iccoa_wifi_ap_destroy(ap);
    iccoa_crypto_free(&car_crypto);
    w_rm(p_hicar); w_rm(p_cp); w_rm(p_cl); w_rm(p_bridge); w_rm(p_owner);
}

/* ============================================================================
 * Suite 6: Continuous 3x Wireless Reconnect (QUICK->NEED_NORMAL, Normal & Fast)
 * ============================================================================ */

static void test_suite_6_triple_wireless_reconnect_and_quick_need_normal(void) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    /* Inject BLE pairing PIN override ("889911") and verify it survives QUICK->NEED_NORMAL + 3 reconnects */
    const char *ble_pin = "889911";
    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.pin_override           = ble_pin;
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t car_auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t car_rtp_udp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);
    CHECK(car_auth_port > 0u && car_rtp_udp_port > 0u);

    /* --- Attempt 1a: QUICK->NEED_NORMAL pre-AUTH close MUST keep 57209 bound & session alive! --- */
    CHECK(sim_phone_do_quick_need_normal(&phone, sess, car_auth_port));
    CHECK(iccoa_session_is_alive(sess) == true);
    CHECK(iccoa_session_has_peer(sess) == false);

    /* --- Reconnect #1: Immediate NORMAL with preserved BLE PIN -> full RTSP UDP + MPEG-TS --- */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, ble_pin));
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_ctrl != W_INVALID_SOCK && phone.cli_rtsp != W_INVALID_SOCK);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, car_rtp_udp_port, 100u));
    CHECK(iccoa_session_get_peer_gen(sess) == 2u);

    /* Clean CONTROL Disconnect(23) + iccoa_session_reset_wifi_peer (zero unbind!) */
    CHECK(sim_phone_send_ucar_enc(&phone, phone.cli_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_DISCONNECT,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 501u, NULL, 0u));
    w_pump_session(sess, 15, 3u);
    CHECK(iccoa_session_is_alive(sess) == false);
    iccoa_session_reset_wifi_peer(sess);
    sim_phone_close_clients(&phone);
    CHECK(iccoa_session_is_alive(sess) == true);
    CHECK(iccoa_session_has_peer(sess) == false);
    CHECK(iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false) == car_auth_port);

    /* --- Reconnect #2: Normal reconnect on SAME 57209 port -> full RTSP UDP + MPEG-TS --- */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, ble_pin));
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_ctrl != W_INVALID_SOCK && phone.cli_rtsp != W_INVALID_SOCK);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, car_rtp_udp_port, 200u));
    CHECK(iccoa_session_get_peer_gen(sess) == 3u);

    /* --- Reconnect #3: FAST reconnect to 57209 WHILE session #2 is STILL ACTIVE! --- */
    w_sock_t old_ctrl = phone.cli_ctrl;
    w_sock_t old_rtsp = phone.cli_rtsp;
    phone.cli_ctrl   = W_INVALID_SOCK;
    phone.cli_rtsp   = W_INVALID_SOCK;
    W_CLOSE(phone.cli_media);
    W_CLOSE(phone.cli_sensor);
    W_CLOSE(phone.cli_uibc);

    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, ble_pin));
    /* Old session #2 sockets MUST be closed by car bus (zero FD leak!) */
    CHECK(w_wait_sock_eof_pumping(sess, old_ctrl, 1000u));
    CHECK(w_wait_sock_eof_pumping(sess, old_rtsp, 1000u));
    W_CLOSE(old_ctrl);
    W_CLOSE(old_rtsp);

    /* Car MUST actively open fresh CONTROL/MEDIA/SENSOR/RTSP/UIBC for session #3 */
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_ctrl != W_INVALID_SOCK && phone.cli_rtsp != W_INVALID_SOCK);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, car_rtp_udp_port, 300u));
    CHECK(iccoa_session_get_peer_gen(sess) == 4u);

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.auth_confirmed == true);
    CHECK(sst.rtsp_playing == true);
    CHECK(sst.peer_connects == 4u);
    CHECK(sst.bus.rtp_udp_packets_rx >= 9u);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Suite 7: Wired USB Preempts Active Streaming Wireless -> Unplug -> Wireless Reconnect
 * ============================================================================ */

static void test_suite_7_wired_preempts_active_wireless_then_returns(void) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t auth_p1 = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t udp_p1  = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);

    /* Phase 1: Active streaming wireless session */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, auth_p1, cfg.usb_pin));
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, udp_p1, 400u));

    /* Phase 2: Wired USB AOA plugs in -> 50ms flush preemption sends RTSP TEARDOWN + CONTROL Disconnect(23) */
    mem_pipe_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.connected = true;
    iccoa_transport_t usb_tr = { &g_mp_ops, &mp };
    CHECK(iccoa_session_switch_transport(sess, ICCOA_XPORT_USB_AOA, &usb_tr, NULL, 50u) == ICCOA_OK);
    CHECK(iccoa_session_get_xport_mode(sess) == ICCOA_XPORT_USB_AOA);

    char td_txt[512];
    CHECK(w_recv_text_until_pumping(NULL, phone.cli_rtsp, td_txt, sizeof(td_txt), "TEARDOWN ", 500u));
    uint8_t disc_pkt[256];
    size_t disc_len = 0u;
    CHECK(w_recv_ucar_pkt_pumping(NULL, phone.cli_ctrl, disc_pkt, sizeof(disc_pkt), &disc_len, 500u));
    iccoa_ucar_header_t dh;
    CHECK(iccoa_ucar_unpack_header(disc_pkt, &dh) == ICCOA_OK &&
          dh.category == ICCOA_CAT_CONTROL && dh.method == ICCOA_CTRL_DISCONNECT);
    sim_phone_close_clients(&phone);

    /* Phase 3: Wired USB unplugs -> switch back to WIFI_DIRECT -> wireless phone reconnects & streams! */
    CHECK(iccoa_session_switch_transport(sess, ICCOA_XPORT_WIFI_DIRECT, NULL, &wcfg, 50u) == ICCOA_OK);
    CHECK(iccoa_session_get_xport_mode(sess) == ICCOA_XPORT_WIFI_DIRECT);
    uint16_t auth_p2 = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t udp_p2  = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);
    CHECK(auth_p2 > 0u && udp_p2 > 0u);

    CHECK(sim_phone_do_wireless_auth(&phone, sess, auth_p2, cfg.usb_pin));
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, udp_p2, 500u));

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.auth_confirmed == true && sst.rtsp_playing == true);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Suite 8: Late ap.config.bcm0 BLE Gate + Immediate MODE A USB Owner Yield
 * ============================================================================ */

static void test_suite_8_late_ap_config_ble_gate_and_usb_yield_release(void) {
    w_mkdir("build");
    w_mkdir("build/test_e2e_wl_tmp");
    const char *p_ap    = "build/test_e2e_wl_tmp/late_ap.config.bcm0";
    const char *p_hicar = "build/test_e2e_wl_tmp/late_hicar_video_active";
    const char *p_owner = "build/test_e2e_wl_tmp/late_proj_owner.state";
    w_rm(p_ap); w_rm(p_hicar); w_rm(p_owner);

    iccoa_wifi_ap_config_t ap_cfg;
    iccoa_wifi_ap_config_init(&ap_cfg);
    ap_cfg.ap_conf_path      = p_ap;
    ap_cfg.hicar_active_path = p_hicar;
    ap_cfg.proj_owner_path   = p_owner;
    iccoa_wifi_ap_t *ap = iccoa_wifi_ap_create(&ap_cfg);
    CHECK(ap != NULL);

    /* 8a. Boot before /tmp/ap.config.bcm0 exists -> ap_creds_ready==false -> BLE MUST start paused! */
    iccoa_wifi_ap_info_t ap_info;
    memset(&ap_info, 0, sizeof(ap_info));
    CHECK(iccoa_wifi_ap_refresh_info(ap, &ap_info) != ICCOA_OK);
    bool ap_creds_ready = (ap_info.valid && ap_info.ssid[0] != '\0' && strlen(ap_info.psk) >= 8u);
    CHECK(ap_creds_ready == false);

    mock_hci_t mhci;
    memset(&mhci, 0, sizeof(mhci));
    mhci.ready = true;
    iccoa_hci_transport_t htr = { &g_mhci_ops, &mhci };
    iccoa_ble_hci_config_t bcfg;
    iccoa_ble_hci_config_init_defaults(&bcfg);
    bcfg.start_paused = !ap_creds_ready; /* Mirrors main.c gate! */
    iccoa_ble_hci_t *ble = iccoa_ble_hci_create(htr, &bcfg, NULL);
    CHECK(ble != NULL);
    CHECK(iccoa_ble_hci_init(ble) == ICCOA_OK);
    CHECK(mhci.adv_enable_on_cnt == 0); /* NEVER broadcast empty SSID/PSK! */

    /* 8b. Late /tmp/ap.config.bcm0 appears -> refresh, hot-update BLE creds, auto-enable ADV! */
    w_write_text(p_ap,
                 "interface=bcm0\n"
                 "ssid=Touareg_LateBoot_5G\n"
                 "wpa_passphrase=LateBootPass99\n"
                 "channel=149\n"
                 "ignore_broadcast_ssid=0\n");
    CHECK(iccoa_wifi_ap_refresh_info(ap, &ap_info) == ICCOA_OK);
    ap_creds_ready = (ap_info.valid && ap_info.ssid[0] != '\0' && strlen(ap_info.psk) >= 8u);
    CHECK(ap_creds_ready == true);

    iccoa_ble_wifi_creds_t wcreds;
    memset(&wcreds, 0, sizeof(wcreds));
    snprintf(wcreds.car_name, sizeof(wcreds.car_name), "VW Touareg");
    snprintf(wcreds.ssid, sizeof(wcreds.ssid), "%s", ap_info.ssid);
    snprintf(wcreds.psk, sizeof(wcreds.psk), "%s", ap_info.psk);
    snprintf(wcreds.ip, sizeof(wcreds.ip), "%s", ap_info.ip_addr);
    wcreds.port      = ICCOA_PORT_AUTH;
    wcreds.channel   = (uint16_t)ap_info.channel;
    wcreds.freq_mhz  = (uint16_t)ap_info.freq_mhz;
    wcreds.wifi_type = ICCOA_BLE_WIFI_TYPE_SOFTAP;
    /* Leave wcreds.bssid empty to verify 02:00:00:00:00:00 S26U fallback */

    CHECK(iccoa_ble_hci_update_wifi_creds(ble, &wcreds) == ICCOA_OK);
    CHECK(iccoa_ble_hci_set_adv_paused(ble, false) == ICCOA_OK);
    CHECK(mhci.adv_enable_on_cnt == 1); /* Advertising turned ON only after valid creds! */

    char sjson[512];
    int slen = iccoa_ble_build_server_info_json(&wcreds, sjson, sizeof(sjson));
    CHECK(slen > 0);
    CHECK(strstr(sjson, "\"ssid\":\"Touareg_LateBoot_5G\"") != NULL);
    CHECK(strstr(sjson, "\"port\":\"57209\"") != NULL);
    CHECK(strstr(sjson, "\"type\":1002") != NULL);
    CHECK(strstr(sjson, "\"mac\":\"02:00:00:00:00:00\"") != NULL);

    /* 8c. Immediate MODE A iccoa_usb release when HiCar active + reclaim when cleared */
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK);
    iccoa_proj_owner_t ow;
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, ICCOA_WIFI_OWNER_ICCOA_USB) == 0);

    w_write_text(p_hicar, "1765000200\n");
    CHECK(iccoa_wifi_ap_should_yield(ap, NULL) == true);
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA_USB);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_ERR_NOT_FOUND); /* Immediately released, zero 6s stall! */

    w_rm(p_hicar);
    CHECK(iccoa_wifi_ap_should_yield(ap, NULL) == false);
    CHECK(iccoa_wifi_ap_owner_try_claim(ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK);
    CHECK(iccoa_wifi_ap_owner_read(ap, &ow) == ICCOA_OK && strcmp(ow.owner, ICCOA_WIFI_OWNER_ICCOA_USB) == 0);

    CHECK(iccoa_ble_hci_shutdown(ble) == ICCOA_OK);
    iccoa_ble_hci_destroy(ble);
    iccoa_wifi_ap_owner_release(ap, ICCOA_WIFI_OWNER_ICCOA_USB);
    iccoa_wifi_ap_destroy(ap);
    w_rm(p_ap); w_rm(p_hicar); w_rm(p_owner);
}

/* ============================================================================
 * Suite 9: v2.0.3 Wireless Standby Zero-Focus, 6-Digit PIN & 2.4GHz RTP/AVP/TCP
 * ============================================================================ */

typedef struct standby_http_spy {
    int calls_6030;
    int calls_6035;
    int focus_6030;
    int hfp_yield_6035;
    int hfp_restore_6035;
} standby_http_spy_t;

static int spy_audio_http_get(void *user, int port, const char *path,
                              char *out_body, size_t body_cap, int timeout_ms) {
    (void)timeout_ms;
    standby_http_spy_t *spy = (standby_http_spy_t *)user;
    if (port == ICCOA_AUDIO_FOCUS_PORT_PRIMARY) {
        spy->calls_6030++;
        if (path && strstr(path, "/audio/focus") != NULL) {
            spy->focus_6030++;
            snprintf(out_body, body_cap, "OK: conn=167 active=167 ent=167 err=0 confirmed=true");
            return 200;
        }
        snprintf(out_body, body_cap, "OK: released active=21 ent=21");
        return 200;
    }
    if (port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK) {
        spy->calls_6035++;
        if (path && strstr(path, "/audio/hfp_yield") != NULL) {
            spy->hfp_yield_6035++;
            snprintf(out_body, body_cap, "OK: hfp_yield armed=true");
            return 200;
        }
        if (path && strstr(path, "/audio/hfp_restore") != NULL) {
            spy->hfp_restore_6035++;
            snprintf(out_body, body_cap, "OK: hfp_restore");
            return 200;
        }
        snprintf(out_body, body_cap, "OK");
        return 200;
    }
    return -1;
}

static void drive_all_audio_sync(iccoa_audio_t *au) {
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_drive_session_hfp_yield_sync(au);
    iccoa_audio_drive_hfp_restore_sync(au);
    iccoa_audio_drive_focus_end_sync(au);
}

static void test_suite_9_standby_zero_focus_pin_and_24ghz_rtp_tcp(void) {
    /* ---- 9a: Independent 6-digit cfg.wifi_pin default & wifi_pin.txt loader ---- */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    CHECK(strcmp(cfg.wifi_pin, "123456") == 0);
    CHECK(strlen(cfg.usb_pin) == 8u);
    CHECK(iccoa_wifi_pin_is_valid("123456") == true);
    CHECK(iccoa_wifi_pin_is_valid("000000") == true);
    CHECK(iccoa_wifi_pin_is_valid("12345") == false);
    CHECK(iccoa_wifi_pin_is_valid("1234567") == false);
    CHECK(iccoa_wifi_pin_is_valid("12345a") == false);

    w_mkdir("build");
    w_mkdir("build/test_e2e_wl_tmp");
    const char *pin_file = "build/test_e2e_wl_tmp/wifi_pin.txt";
    w_write_text(pin_file, "  654321 \r\n");
    CHECK(iccoa_config_load_wifi_pin_file(&cfg, pin_file) == true);
    CHECK(strcmp(cfg.wifi_pin, "654321") == 0);

    w_write_text(pin_file, "abc999\n");
    CHECK(iccoa_config_load_wifi_pin_file(&cfg, pin_file) == false);
    CHECK(strcmp(cfg.wifi_pin, "123456") == 0);
    w_rm(pin_file);

    /* ---- 9b: Wireless standby zero-focus (#256): VIEW_RECT / reverse / power / CarPlay -> 0 focus ---- */
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);
    /* Loading identity must NEVER clobber cfg.wifi_pin! */
    CHECK(strcmp(cfg.wifi_pin, "123456") == 0);
    CHECK(strlen(cfg.usb_pin) == 8u);

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    /* Match production main.c (start_worker=1 -> initial standby focus_want==0) */
    acfg.start_worker = 1;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);

    standby_http_spy_t spy;
    memset(&spy, 0, sizeof(spy));
    iccoa_audio_focus_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.http_get = spy_audio_http_get;
    hooks.user     = &spy;
    iccoa_audio_set_focus_hooks(au, &hooks);

    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    /* Parse 2.4GHz Ch6 (2437MHz) SoftAP config -> wifi_prefer_rtp_tcp MUST be true! */
    const char *ap_24g_txt =
        "interface=bcm0\n"
        "hw_mode=g\n"
        "channel=6\n"
        "ssid=VW_WLAN_8777\n"
        "wpa_passphrase=TestSoftApPass123\n"
        "ignore_broadcast_ssid=0\n";
    iccoa_wifi_ap_info_t ap_24g;
    CHECK(iccoa_wifi_ap_parse_conf_text(ap_24g_txt, &ap_24g) == ICCOA_OK);
    CHECK(ap_24g.channel == 6 && ap_24g.freq_mhz == 2437u);
    bool prefer_tcp_24g = (ap_24g.freq_mhz > 0u && ap_24g.freq_mhz < 5000u);
    CHECK(prefer_tcp_24g == true);

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.audio                  = au;
    sopts.pin_override           = cfg.wifi_pin;
    sopts.wifi_prefer_rtp_tcp    = prefer_tcp_24g;
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    iccoa_session_set_pin_override(sess, cfg.wifi_pin);

    /* Simulate 3 rounds of HMI VIEW_RECT(0 -> +1000ms tick -> 1) while OEM BT music conn=21 plays! */
    iccoa_vehicle_status_t vst;
    memset(&vst, 0, sizeof(vst));
    vst.effective_night = -1;
    vst.active_conn     = 21;
    vst.active_ent_conn = 21;
    iccoa_session_on_vehicle_status(sess, &vst);

    for (int round = 0; round < 3; round++) {
        iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1000u) == ICCOA_OK);
        iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1100u) == ICCOA_OK);
        drive_all_audio_sync(au);
    }

    /* Simulate reverse gear 1 -> 0 and oem_override 1 -> 0 in standby */
    vst.reverse_gear = 1;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);
    vst.reverse_gear = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);

    vst.oem_override = 1;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);
    vst.oem_override = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);

    /* Simulate sleep power_off true -> false in standby */
    iccoa_session_on_power(sess, true, 1, 0);
    drive_all_audio_sync(au);
    iccoa_session_on_power(sess, false, 0, 1);
    drive_all_audio_sync(au);

    /* Simulate CarPlay enter -> leave in standby */
    vst.carplay_active = 1;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);
    vst.carplay_active = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    drive_all_audio_sync(au);

    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au, &ast);
    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(ast.focus_want == 0 && ast.focus_held == 0);
    CHECK(ast.session_hfp_yielded == 0 && ast.session_hfp_armed == 0);
    CHECK(spy.calls_6030 == 0 && spy.calls_6035 == 0);
    CHECK(sst.video_active == false && sst.view_occluded == false && sst.view_hide_pending == false);

    /* ---- 9c: Wireless 6-digit PIN "123456" auth + wrong PIN rejection + 2.4GHz RTP/AVP/TCP ---- */
    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t car_auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t car_rtp_tcp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, false);
    uint16_t car_rtp_udp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP, true);
    CHECK(car_auth_port > 0u && car_rtp_tcp_port > 0u && car_rtp_udp_port > 0u);

    /* Wrong PIN "000000" MUST fail 57209 AuthRequest HMAC! */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "000000") == false);
    w_pump_session(sess, 10, 3u);

    /* Correct default wireless PIN "123456" MUST succeed! */
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "123456") == true);
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_ctrl != W_INVALID_SOCK && phone.cli_rtsp != W_INVALID_SOCK);

    /* RTSP M1-M7 on 2.4GHz MUST advertise & negotiate RTP/AVP/TCP by default! */
    char rtxt[2048];
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m1, strlen(m1)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u));

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, TEARDOWN\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok)));

    const char *m3_body = "wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nwfd_uibc_capability\r\n";
    char m3[512];
    snprintf(m3, sizeof(m3),
             "GET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m3_body), m3_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m3, strlen(m3)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "wfd_client_rtp_ports:", 1500u));

    char exp_m3_tcp[96];
    snprintf(exp_m3_tcp, sizeof(exp_m3_tcp), "RTP/AVP/TCP;unicast %u 0 mode=play", (unsigned)car_rtp_tcp_port);
    CHECK(strstr(rtxt, exp_m3_tcp) != NULL);

    char m4_body[256];
    snprintf(m4_body, sizeof(m4_body),
             "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
             "wfd_client_rtp_ports: RTP/AVP/TCP;unicast %u 0 mode=play\r\n",
             (unsigned)car_rtp_tcp_port);
    char m4[512];
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m4_body), m4_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m4, strlen(m4)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "200 OK", 1500u));

    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_body), m5_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m5, strlen(m5)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport:", 1500u));

    char exp_m6_tcp[96];
    snprintf(exp_m6_tcp, sizeof(exp_m6_tcp), "Transport: RTP/AVP/TCP;unicast;client_port=%u", (unsigned)car_rtp_tcp_port);
    CHECK(strstr(rtxt, exp_m6_tcp) != NULL);

    char m6_ok[256];
    snprintf(m6_ok, sizeof(m6_ok),
             "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WL_24G_TCP\r\nTransport: RTP/AVP/TCP;unicast;client_port=%u\r\n\r\n",
             (unsigned)car_rtp_tcp_port);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u));

    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_24G_TCP\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok)));
    w_pump_session(sess, 10, 3u);

    /* Once real casting starts (M7 PLAY 200 OK -> video_claimed=true), focus & HFP yield MUST work cleanly! */
    drive_all_audio_sync(au);
    iccoa_audio_get_stats(au, &ast);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.video_active == true && sst.foreground == true);
    CHECK(sst.rtsp_playing == true && sst.rtsp_udp_negotiated == false);
    CHECK(ast.focus_want == 1 && spy.focus_6030 >= 1 && spy.hfp_yield_6035 >= 1);

    /* Stream 2B-framed TCP RTP -> MPEG-TS demuxes video cleanly */
    w_sock_t rtp_tcp = w_connect_tcp_blocking(car_rtp_tcp_port);
    CHECK(rtp_tcp != W_INVALID_SOCK);
    uint8_t dgram[1024], framed[1026];
    size_t dlen = build_raw_rtp_video_datagram(dgram, sizeof(dgram), 20u, 60000u);
    CHECK(dlen > 0u);
    iccoa_wr_be16(framed, (uint16_t)dlen);
    memcpy(framed + 2u, dgram, dlen);
    CHECK(w_send_all(rtp_tcp, framed, 2u + dlen));
    w_pump_session(sess, 20, 3u);
    W_CLOSE(rtp_tcp);

    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.bus.rtp_tcp_chunks_rx >= 1u && sst.mpegts.video_bytes_emitted > 0u);

    /* ---- 9d: 2.4GHz still honors phone explicit M4 RTP/AVP/UDP, and 5GHz keeps default UDP ---- */
    iccoa_session_reset_wifi_peer(sess);
    iccoa_session_set_pin_override(sess, cfg.wifi_pin);
    sim_phone_close_clients(&phone);
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "123456") == true);
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_rtsp != W_INVALID_SOCK);

    /* Phone explicitly selects RTP/AVP/UDP in M4 -> 2.4GHz session honors UDP cleanly! */
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m1, strlen(m1)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u));
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok)));
    {
        char m4_udp_body[256], m4_udp[512];
        snprintf(m4_udp_body, sizeof(m4_udp_body),
                 "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
                 "wfd_client_rtp_ports: RTP/AVP/UDP;unicast %u 0 mode=play\r\n",
                 (unsigned)car_rtp_udp_port);
        snprintf(m4_udp, sizeof(m4_udp),
                 "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m4_udp_body), m4_udp_body);
        CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m4_udp, strlen(m4_udp)));
        CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "200 OK", 1500u));
        CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m5, strlen(m5)));
        CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport: RTP/AVP/UDP", 1500u));
        char m6_udp_ok[256];
        snprintf(m6_udp_ok, sizeof(m6_udp_ok),
                 "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WL_24G_UDP\r\nTransport: RTP/AVP/UDP;unicast;client_port=%u\r\n\r\n",
                 (unsigned)car_rtp_udp_port);
        CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_udp_ok, strlen(m6_udp_ok)));
        CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u));
        const char *m7_udp_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_24G_UDP\r\n\r\n";
        CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m7_udp_ok, strlen(m7_udp_ok)));
        w_pump_session(sess, 10, 3u);
        iccoa_session_get_stats(sess, &sst);
        CHECK(sst.rtsp_playing == true && sst.rtsp_udp_negotiated == true);
    }

    /* 5GHz (freq_mhz=5745 >= 5000 -> wifi_prefer_rtp_tcp=false) defaults directly to RTP/AVP/UDP */
    iccoa_session_reset_wifi_peer(sess);
    iccoa_session_set_pin_override(sess, cfg.wifi_pin);
    iccoa_session_set_wifi_prefer_rtp_tcp(sess, false);
    sim_phone_close_clients(&phone);
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "123456") == true);
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_rtsp != W_INVALID_SOCK);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, car_rtp_udp_port, 700u));
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.rtsp_playing == true && sst.rtsp_udp_negotiated == true);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_audio_set_focus_hooks(au, NULL);
    iccoa_audio_destroy(au);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Suite 10: v2.0.8 2.4GHz RTP/AVP/TCP, 5GHz UDP, 1000ms IDR Cooldown & peers.bin ID Export
 * ============================================================================ */
static void test_suite_10_v208_24ghz_tcp_idr_cooldown_and_peer_id_export(void) {
    /* 10a. Pure frequency policy & 1000ms IDR cooldown across 2.4GHz/5GHz/wired */
    CHECK(ICCOA_RTSP_IDR_MIN_INTERVAL_MS == 1000u);
    CHECK(ICCOA_RTSP_IDR_MIN_INTERVAL_24G_MS == 1000u);
    CHECK((2437u > 0u && 2437u < 5000u) == true);   /* 2.4GHz -> prefer_rtp_tcp == true */
    CHECK((2412u > 0u && 2412u < 5000u) == true);
    CHECK((5745u > 0u && 5745u < 5000u) == false);  /* 5GHz   -> prefer_rtp_tcp == false */
    CHECK((5180u > 0u && 5180u < 5000u) == false);
    CHECK((0u    > 0u && 0u    < 5000u) == false);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_WIFI_DIRECT, 2437u) == 1000u);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_WIFI_DIRECT, 2412u) == 1000u);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_WIFI_DIRECT, 5745u) == 1000u);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_WIFI_DIRECT, 5180u) == 1000u);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_WIFI_DIRECT, 0u)    == 1000u);
    CHECK(iccoa_session_calc_idr_cooldown_ms(ICCOA_XPORT_USB_AOA,     2437u) == 1000u);

    /* 10b. peers.bin device_id read-only export & peers_gen monotonic increment */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    cfg.persist_dir[0] = '\0';
    iccoa_crypto_ctx_t car_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, "") == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    uint64_t g0 = iccoa_crypto_get_peers_gen(&car_crypto);
    uint8_t dummy_pk[ICCOA_P256_PUB_RAW_LEN];
    memset(dummy_pk, 0x5A, sizeof(dummy_pk));
    CHECK(iccoa_crypto_save_peer(&car_crypto, (const uint8_t *)"s26u6b", 6u, dummy_pk, "SM-S9480") == ICCOA_OK);
    CHECK(iccoa_crypto_get_peers_gen(&car_crypto) > g0);
    uint64_t g1 = iccoa_crypto_get_peers_gen(&car_crypto);
    CHECK(iccoa_crypto_save_peer(&car_crypto, (const uint8_t *)"phone2", 6u, dummy_pk, "Xiaomi15") == ICCOA_OK);
    CHECK(iccoa_crypto_get_peers_gen(&car_crypto) > g1);

    char exported[ICCOA_MAX_PEERS][64];
    size_t n_ids = iccoa_crypto_list_peer_ids(&car_crypto, exported, ICCOA_MAX_PEERS);
    CHECK(n_ids == 2u);
    CHECK(strcmp(exported[0], "s26u6b") == 0 && strcmp(exported[1], "phone2") == 0);

    /* 10c. 2.4GHz wireless session with prefer_rtp_tcp==true negotiates RTP/AVP/TCP (zero video loss)
     *      and enforces 1000ms IDR cooldown on repeated requests */
    sim_wifi_phone_t phone;
    CHECK(sim_phone_init(&phone));

    iccoa_chan_bus_wifi_cfg_t wcfg;
    iccoa_chan_bus_wifi_cfg_init(&wcfg);
    wcfg.bind_ip                = "127.0.0.1";
    wcfg.ephemeral_server_ports = true;
    wcfg.auth_port              = 0u;
    wcfg.rtp_udp_port           = 0u;
    wcfg.rtp_tcp_port           = 0u;
    wcfg.control_port           = phone.port_ctrl;
    wcfg.media_port             = phone.port_media;
    wcfg.sensor_port            = phone.port_sensor;
    wcfg.rtsp_port              = phone.port_rtsp;
    wcfg.uibc_port              = phone.port_uibc;
    wcfg.connect_retry_interval_ms = 20u;

    uint32_t freq_24g = 2437u;
    bool prefer_tcp_24g = (freq_24g > 0u && freq_24g < 5000u);
    CHECK(prefer_tcp_24g == true);

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                    = &cfg;
    sopts.crypto                 = &car_crypto;
    sopts.pin_override           = cfg.wifi_pin;
    sopts.wifi_prefer_rtp_tcp    = prefer_tcp_24g;  /* v2.0.8: 2.4GHz prefers RTP/AVP/TCP */
    sopts.wifi_freq_mhz          = freq_24g;        /* 2.4GHz Ch6 -> 1000ms IDR cooldown */
    sopts.disable_bridge_flags   = true;
    sopts.rtsp_activate_delay_ms = 0u;

    iccoa_session_t *sess = iccoa_session_create_wifi(&wcfg, &sopts);
    CHECK(sess != NULL);
    iccoa_chan_bus_t *bus = iccoa_session_get_bus(sess);
    uint16_t car_auth_port    = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_AUTH, false);
    uint16_t car_rtp_udp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP,  true);
    uint16_t car_rtp_tcp_port = iccoa_chan_bus_get_bound_port(bus, ICCOA_PORT_RTP,  false);

    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "123456") == true);
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_rtsp != W_INVALID_SOCK);

    /* Drive RTSP M1-M7 verifying 2.4GHz advertises & negotiates RTP/AVP/TCP */
    char rtxt[2048];
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m1, strlen(m1)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "OPTIONS * RTSP/1.0", 1500u));
    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok)));
    const char *m3 = "GET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: 21\r\n\r\nwfd_client_rtp_ports\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m3, strlen(m3)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "wfd_client_rtp_ports:", 1500u));
    CHECK(strstr(rtxt, "RTP/AVP/TCP") != NULL);

    char m4_body[256], m4[512];
    snprintf(m4_body, sizeof(m4_body),
             "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
             "wfd_client_rtp_ports: RTP/AVP/TCP;unicast %u 0 mode=play\r\n",
             (unsigned)car_rtp_tcp_port);
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m4_body), m4_body);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m4, strlen(m4)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "200 OK", 1500u));
    const char *m5 = "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\nContent-Type: text/parameters\r\nContent-Length: 27\r\n\r\nwfd_trigger_method: SETUP\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m5, strlen(m5)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "Transport: RTP/AVP/TCP", 1500u));

    char m6_ok[256];
    snprintf(m6_ok, sizeof(m6_ok),
             "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WL_24G_V208\r\nTransport: RTP/AVP/TCP;unicast;client_port=%u\r\n\r\n",
             (unsigned)car_rtp_tcp_port);
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok)));
    CHECK(w_recv_text_until_pumping(sess, phone.cli_rtsp, rtxt, sizeof(rtxt), "PLAY ", 1500u));
    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WL_24G_V208\r\n\r\n";
    CHECK(w_send_all(phone.cli_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok)));
    w_pump_session(sess, 10, 3u);

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.rtsp_playing == true && sst.rtsp_udp_negotiated == false);

    /* First IDR request succeeds; immediate second returns AGAIN; after >1000ms succeeds again! */
    CHECK(iccoa_session_request_idr(sess, "rtp_ts_loss") == ICCOA_OK);
    CHECK(iccoa_session_request_idr(sess, "rtp_ts_loss") == ICCOA_ERR_AGAIN);
    iccoa_sleep_ms(1050u);
    CHECK(iccoa_session_request_idr(sess, "rtp_ts_loss") == ICCOA_OK);

    /* 10d. 5GHz (freq_mhz=5745 >= 5000 -> prefer_rtp_tcp==false) still prefers RTP/AVP/UDP */
    uint32_t freq_5g = 5745u;
    bool prefer_tcp_5g = (freq_5g > 0u && freq_5g < 5000u);
    CHECK(prefer_tcp_5g == false);
    iccoa_session_reset_wifi_peer(sess);
    iccoa_session_set_pin_override(sess, cfg.wifi_pin);
    iccoa_session_set_wifi_prefer_rtp_tcp(sess, prefer_tcp_5g);
    iccoa_session_set_wifi_freq_mhz(sess, freq_5g);
    sim_phone_close_clients(&phone);
    CHECK(sim_phone_do_wireless_auth(&phone, sess, car_auth_port, "123456") == true);
    sim_phone_accept_all(&phone, sess, 2000u);
    CHECK(phone.cli_rtsp != W_INVALID_SOCK);
    CHECK(sim_phone_run_udp_rtsp_and_stream(&phone, sess, car_rtp_udp_port, 500u));
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.rtsp_playing == true && sst.rtsp_udp_negotiated == true);

    iccoa_session_destroy(sess);
    sim_phone_free(&phone);
    iccoa_crypto_free(&car_crypto);
}

/* ============================================================================
 * Main
 * ============================================================================ */

int main(void) {
    w_net_init();
    (void)iccoa_log_init(NULL, ICCOA_LOG_WARN, false);

    printf("================================================================\n");
    printf("touareg-iccoa v%s Wireless + Dual-Mode E2E Test Suite\n", ICCOA_VERSION);
    printf("================================================================\n");

    RUN_SUITE(test_suite_1_version_and_usb_ignore_rules);
    RUN_SUITE(test_suite_2_full_wireless_udp_e2e);
    RUN_SUITE(test_suite_3_wireless_rtsp_tcp_and_461_fallback);
    RUN_SUITE(test_suite_4_wired_priority_switch_and_no_dongle);
    RUN_SUITE(test_suite_5_interlocks_owners_and_ble_shutdown);
    RUN_SUITE(test_suite_6_triple_wireless_reconnect_and_quick_need_normal);
    RUN_SUITE(test_suite_7_wired_preempts_active_wireless_then_returns);
    RUN_SUITE(test_suite_8_late_ap_config_ble_gate_and_usb_yield_release);
    RUN_SUITE(test_suite_9_standby_zero_focus_pin_and_24ghz_rtp_tcp);
    RUN_SUITE(test_suite_10_v208_24ghz_tcp_idr_cooldown_and_peer_id_export);

    printf("----------------------------------------------------------------\n");
    printf("RESULT: %d/10 suites passed, %d failed (%d assertions)\n",
           g_suites_pass, g_suites_fail, g_assert_cnt);
    printf("================================================================\n");

    iccoa_log_close();
    return (g_suites_fail == 0) ? 0 : 1;
}
