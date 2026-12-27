/**
 * @file test_e2e_s26u.c
 * @brief Full End-to-End Windows/Host C11 Integration Test simulating user's
 *        Samsung Galaxy S26 Ultra (SM-S9480, com.samsung.android.carlink 3.2.00.38,
 *        version=1793, workModes=781) over an in-memory USB AOA Bulk pipe.
 *
 * Exercises the EXACT production C11 stack:
 *   iccoa_usb_aoa (Mux + Dynamic Routing + Watchdog + Filtering)
 *   + iccoa_session + iccoa_crypto (mbedTLS 3.6.2) + iccoa_crc_pb
 *   + iccoa_mpegts + iccoa_nvdec + iccoa_audio (FAAD2 2.11) + iccoa_vehicle (HUD/UDP)
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <direct.h>
#include <sys/utime.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

#include <math.h>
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
#include "iccoa_session.h"

/* ============================================================================
 * 1. Assertion Harness
 * ============================================================================ */

static int g_suite_pass = 0;
static int g_suite_fail = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_suite_fail++; \
        return; \
    } \
} while (0)

#define RUN_SUITE(fn) do { \
    int _before = g_suite_fail; \
    printf("[RUN ] %s ...\n", #fn); \
    fn(); \
    if (g_suite_fail == _before) { \
        g_suite_pass++; \
        printf("[PASS] %s\n", #fn); \
    } else { \
        printf("[FAIL] %s\n", #fn); \
    } \
} while (0)

static bool file_exists(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fclose(fp);
    return true;
}

/* ============================================================================
 * 2. In-Memory Bidirectional AOA Bulk Pipe (iccoa_transport_ops_t)
 *    - phone_to_car : stream byte queue (QNX rx_ring models stream reassembly)
 *    - car_to_phone : STRICT Android kernel f_accessory.c acc_read() packet
 *      truncation queue! Every write_bulk() enqueues USB packet(s) <= 16384B;
 *      phone acc_read(count) dequeues ONE packet and HARD-TRUNCATES & flags
 *      truncation_errors whenever pkt.len > remaining count (guaranteeing any
 *      header+body coalescing bug FAILS 100% deterministically!).
 * ============================================================================ */

typedef struct mem_byte_queue {
    uint8_t *buf;
    size_t   cap;
    size_t   head;
    size_t   tail;
    size_t   used;
} mem_byte_queue_t;

static void mq_init(mem_byte_queue_t *q, size_t cap) {
    memset(q, 0, sizeof(*q));
    q->buf = (uint8_t *)malloc(cap);
    q->cap = cap;
}

static void mq_free(mem_byte_queue_t *q) {
    free(q->buf);
    memset(q, 0, sizeof(*q));
}

static int mq_push(mem_byte_queue_t *q, const uint8_t *data, size_t len) {
    if (len == 0) return ICCOA_OK;
    if (q->used + len > q->cap) return ICCOA_ERR_OVERFLOW;
    size_t first = ICCOA_MIN(len, q->cap - q->tail);
    memcpy(q->buf + q->tail, data, first);
    if (len > first) {
        memcpy(q->buf, data + first, len - first);
    }
    q->tail = (q->tail + len) % q->cap;
    q->used += len;
    return ICCOA_OK;
}

static size_t mq_pop(mem_byte_queue_t *q, uint8_t *dst, size_t max_len) {
    size_t take = ICCOA_MIN(max_len, q->used);
    if (take == 0) return 0;
    size_t first = ICCOA_MIN(take, q->cap - q->head);
    memcpy(dst, q->buf + q->head, first);
    if (take > first) {
        memcpy(dst + first, q->buf, take - first);
    }
    q->head = (q->head + take) % q->cap;
    q->used -= take;
    return take;
}

#define ACC_PKT_QUEUE_CAP    512u
#define ACC_BULK_BUFFER_SIZE 16384u

typedef struct acc_usb_pkt {
    uint8_t *data;
    size_t   len;
} acc_usb_pkt_t;

typedef struct acc_pkt_queue {
    acc_usb_pkt_t pkts[ACC_PKT_QUEUE_CAP];
    size_t        head;
    size_t        tail;
    size_t        count;
    uint64_t      pkts_pushed;
    uint64_t      truncation_errors;
} acc_pkt_queue_t;

static void acc_pq_init(acc_pkt_queue_t *q) {
    memset(q, 0, sizeof(*q));
}

static void acc_pq_clear(acc_pkt_queue_t *q) {
    while (q->count > 0u) {
        free(q->pkts[q->head].data);
        q->pkts[q->head].data = NULL;
        q->pkts[q->head].len  = 0;
        q->head = (q->head + 1u) % ACC_PKT_QUEUE_CAP;
        q->count--;
    }
    q->head = 0;
    q->tail = 0;
}

static void acc_pq_free(acc_pkt_queue_t *q) {
    acc_pq_clear(q);
}

/* Each write_bulk() enqueues USB Bulk OUT packets chunked at f_accessory.c BULK_BUFFER_SIZE (16384B) */
static int acc_pq_push_bulk(acc_pkt_queue_t *q, const uint8_t *data, size_t len) {
    if (len == 0u) return ICCOA_OK;
    size_t off = 0u;
    while (off < len) {
        if (q->count >= ACC_PKT_QUEUE_CAP) {
            return ICCOA_ERR_OVERFLOW;
        }
        size_t chunk = ICCOA_MIN(len - off, ACC_BULK_BUFFER_SIZE);
        uint8_t *copy = (uint8_t *)malloc(chunk);
        if (!copy) {
            return ICCOA_ERR_NOMEM;
        }
        memcpy(copy, data + off, chunk);
        q->pkts[q->tail].data = copy;
        q->pkts[q->tail].len  = chunk;
        q->tail = (q->tail + 1u) % ACC_PKT_QUEUE_CAP;
        q->count++;
        q->pkts_pushed++;
        off += chunk;
    }
    return ICCOA_OK;
}

/* Models Android f_accessory.c acc_read() loop in S26U LK6/a.a(need, dst):
 * every USB packet is consumed atomically; if pkt.len > remaining count, excess bytes
 * are HARD-TRUNCATED & DISCARDED and truncation_errors is incremented! */
static bool acc_pq_read_exact(acc_pkt_queue_t *q, uint8_t *dst, size_t need) {
    size_t got = 0u;
    while (got < need) {
        if (q->count == 0u) {
            return false;
        }
        acc_usb_pkt_t pkt = q->pkts[q->head];
        q->pkts[q->head].data = NULL;
        q->pkts[q->head].len  = 0;
        q->head = (q->head + 1u) % ACC_PKT_QUEUE_CAP;
        q->count--;

        size_t rem  = need - got;
        size_t take = ICCOA_MIN(pkt.len, rem);
        if (pkt.len > rem) {
            q->truncation_errors++;
            fprintf(stderr, "  [ACC_READ HARD TRUNCATION!] pkt.len=%zu > acc_read(%zu) -> %zu tail bytes DROPPED!\n",
                    pkt.len, rem, pkt.len - rem);
        }
        if (take > 0u && pkt.data) {
            memcpy(dst + got, pkt.data, take);
        }
        free(pkt.data);
        got += take;
    }
    return true;
}

typedef struct mock_aoa_pipe {
    mem_byte_queue_t phone_to_car;
    acc_pkt_queue_t  car_to_phone;
    bool             connected;
    int              reset_calls;
} mock_aoa_pipe_t;

static void pipe_init(mock_aoa_pipe_t *p) {
    memset(p, 0, sizeof(*p));
    mq_init(&p->phone_to_car, 1024u * 1024u);
    acc_pq_init(&p->car_to_phone);
    p->connected = true;
}

static void pipe_free(mock_aoa_pipe_t *p) {
    mq_free(&p->phone_to_car);
    acc_pq_free(&p->car_to_phone);
}

static int pipe_read_bulk(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_aoa_pipe_t *p = (mock_aoa_pipe_t *)impl;
    if (!p->connected && p->phone_to_car.used == 0) return ICCOA_ERR_IO;
    return (int)mq_pop(&p->phone_to_car, buf, max_len);
}

static int pipe_write_bulk(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_aoa_pipe_t *p = (mock_aoa_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_IO;
    return acc_pq_push_bulk(&p->car_to_phone, data, len);
}

static int pipe_reset_device(void *impl) {
    mock_aoa_pipe_t *p = (mock_aoa_pipe_t *)impl;
    p->reset_calls++;
    p->connected = false;
    return ICCOA_OK;
}

static bool pipe_is_connected(void *impl) {
    mock_aoa_pipe_t *p = (mock_aoa_pipe_t *)impl;
    return p->connected;
}

static void pipe_close(void *impl) {
    mock_aoa_pipe_t *p = (mock_aoa_pipe_t *)impl;
    p->connected = false;
}

static const iccoa_transport_ops_t g_mock_pipe_ops = {
    .read_bulk     = pipe_read_bulk,
    .write_bulk    = pipe_write_bulk,
    .reset_device  = pipe_reset_device,
    .is_connected  = pipe_is_connected,
    .close_session = pipe_close
};

/* Phone-side raw AOA 8B BE mux frame write (with <8B 0x00 wire padding!) */
static void phone_send_mux_frame(mock_aoa_pipe_t *p, uint32_t ch, const uint8_t *data, size_t len) {
    uint8_t hdr[8];
    iccoa_wr_be32(hdr + 0, ch);
    iccoa_wr_be32(hdr + 4, (uint32_t)len);
    (void)mq_push(&p->phone_to_car, hdr, 8);
    if (len < 8u) {
        uint8_t pad[8] = {0};
        if (len > 0) memcpy(pad, data, len);
        (void)mq_push(&p->phone_to_car, pad, 8);
    } else {
        (void)mq_push(&p->phone_to_car, data, len);
    }
}

/* Phone-side raw AOA 8B BE mux frame read strictly modeling S26U LK6/c.run():
 *   1) acc_read(8) for 8-byte header
 *   2) acc_read(max(len, 8)) for body
 * Fails immediately if f_accessory.c packet truncation occurred (e.g. coalesced write)! */
static bool phone_recv_mux_frame(mock_aoa_pipe_t *p, uint32_t *out_ch,
                                 uint8_t *out_buf, size_t cap, size_t *out_len) {
    if (p->car_to_phone.count == 0u) return false;
    uint64_t trunc_before = p->car_to_phone.truncation_errors;
    uint8_t hdr[8];
    if (!acc_pq_read_exact(&p->car_to_phone, hdr, 8u)) return false;
    if (p->car_to_phone.truncation_errors != trunc_before) return false;

    uint32_t ch  = iccoa_rd_be32(hdr + 0);
    uint32_t len = iccoa_rd_be32(hdr + 4);
    size_t wire  = (len < 8u) ? 8u : (size_t)len;
    if (wire > cap) return false;

    if (len < 8u) {
        uint8_t tmp_pad[8];
        if (!acc_pq_read_exact(&p->car_to_phone, tmp_pad, 8u)) return false;
        if (len > 0u) memcpy(out_buf, tmp_pad, len);
    } else {
        if (!acc_pq_read_exact(&p->car_to_phone, out_buf, len)) return false;
    }
    if (p->car_to_phone.truncation_errors != trunc_before) return false;

    *out_ch  = ch;
    *out_len = (size_t)len;
    return true;
}

static void phone_send_ch1_create(mock_aoa_pipe_t *p, int32_t port, int32_t ch,
                                  uint8_t sock_type, uint8_t msg_type) {
    iccoa_mux_create_sock_msg_t m = { port, ch, sock_type, msg_type };
    uint8_t wire[10];
    (void)iccoa_mux_pack_create_sock(wire, &m);
    phone_send_mux_frame(p, ICCOA_MUX_CH_CONTROL_MUX, wire, sizeof(wire));
}

static void drain_car_poll(iccoa_session_t *sess) {
    while (iccoa_session_is_alive(sess)) {
        int rc = iccoa_session_poll_once(sess, 0u);
        if (rc <= 0) break;
    }
}

/* ============================================================================
 * 3. Helpers: Real ISO 14496-3 ADTS AAC-LC + MPEG-TS + RTP/TCP Builders
 * ============================================================================ */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   bit_pos;
} e2e_bitw_t;

static void e2e_bw_put(e2e_bitw_t *bw, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        size_t byte_i = bw->bit_pos >> 3;
        int bit_i = 7 - (int)(bw->bit_pos & 7u);
        if (byte_i < bw->cap && ((val >> i) & 1u)) {
            bw->buf[byte_i] |= (uint8_t)(1u << bit_i);
        }
        bw->bit_pos++;
    }
}

static size_t build_adts_aac_48k_stereo(uint8_t *out, size_t cap,
                                        uint8_t global_gain, uint8_t code5, int extra_fil) {
    uint8_t pl[64];
    memset(pl, 0, sizeof(pl));
    e2e_bitw_t bw = { pl, sizeof(pl), 0 };

    e2e_bw_put(&bw, 1u, 3); /* ID_CPE */
    e2e_bw_put(&bw, 0u, 4); /* tag */
    e2e_bw_put(&bw, 1u, 1); /* common_window */
    e2e_bw_put(&bw, 0u, 1);
    e2e_bw_put(&bw, 0u, 2);
    e2e_bw_put(&bw, 0u, 1);
    e2e_bw_put(&bw, 1u, 6);
    e2e_bw_put(&bw, 0u, 1);
    e2e_bw_put(&bw, 0u, 2); /* ms_mask_present */

    for (int ch = 0; ch < 2; ch++) {
        e2e_bw_put(&bw, global_gain, 8);
        e2e_bw_put(&bw, 1u, 4);
        e2e_bw_put(&bw, 1u, 5);
        e2e_bw_put(&bw, 0u, 1);
        e2e_bw_put(&bw, 0u, 1);
        e2e_bw_put(&bw, 0u, 1);
        e2e_bw_put(&bw, 0u, 1);
        e2e_bw_put(&bw, (uint32_t)(code5 & 0x1Fu), 5);
    }
    if (extra_fil > 0 && extra_fil <= 14) {
        e2e_bw_put(&bw, 6u, 3);
        e2e_bw_put(&bw, (uint32_t)extra_fil, 4);
        for (int i = 0; i < extra_fil; i++) e2e_bw_put(&bw, 0u, 8);
    }
    e2e_bw_put(&bw, 7u, 3); /* ID_END */

    size_t pl_len = (bw.bit_pos + 7u) / 8u;
    size_t total  = 7u + pl_len;
    if (total > cap) return 0;

    out[0] = 0xFFu;
    out[1] = 0xF1u;
    out[2] = (uint8_t)((1u << 6) | (3u << 2)); /* AAC-LC, 48kHz */
    out[3] = (uint8_t)((2u << 6) | ((total >> 11) & 0x03u)); /* stereo */
    out[4] = (uint8_t)((total >> 3) & 0xFFu);
    out[5] = (uint8_t)(((total & 0x07u) << 5) | 0x1Fu);
    out[6] = 0xFCu;
    memcpy(out + 7u, pl, pl_len);
    return total;
}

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
        if (af_total > 1u) {
            pkt[5] = 0x00u;
        }
        if (plen > 0) memcpy(pkt + 4u + af_total, payload, plen);
    } else {
        pkt[3] = (uint8_t)(0x10u | (cc & 0x0Fu));
        memcpy(pkt + 4u, payload, 184u);
    }
}

static size_t wrap_rtp_tcp(uint8_t *out, size_t cap, uint16_t seq, uint32_t ts,
                           int marker, const uint8_t *ts_data, size_t ts_len) {
    size_t rtp_len = 12u + ts_len;
    if (2u + rtp_len > cap) return 0;
    iccoa_wr_be16(out, (uint16_t)rtp_len);
    uint8_t *r = out + 2u;
    r[0] = 0x80u; /* V=2 */
    r[1] = (uint8_t)((marker ? 0x80u : 0x00u) | 33u); /* PT=33 MP2T */
    iccoa_wr_be16(r + 2u, seq);
    iccoa_wr_be32(r + 4u, ts);
    iccoa_wr_be32(r + 8u, 0x53323655u); /* 'S26U' SSRC */
    memcpy(r + 12u, ts_data, ts_len);
    return 2u + rtp_len;
}

/* ============================================================================
 * 4. Simulated S26 Ultra Phone Helpers (3.2.00.38, v=1793, workModes=781)
 * ============================================================================ */

static int phone_send_ucar_enc(mock_aoa_pipe_t *pipe, iccoa_crypto_ctx_t *phone_crypto,
                               const uint8_t session_key[16], uint32_t ch,
                               uint8_t cat, uint16_t method, uint8_t fmt, uint8_t msg_type,
                               uint32_t seq, const uint8_t *body, size_t body_len) {
    iccoa_ucar_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq         = seq;
    hdr.timestamp   = 1765000000u;
    hdr.source      = ICCOA_SRC_PHONE;
    hdr.data_format = fmt;
    hdr.msg_type    = msg_type;
    hdr.category    = cat;
    hdr.method      = method;

    uint8_t plain[4096];
    uint8_t enc[4200];
    size_t plain_len = 0, enc_len = 0;
    int rc = iccoa_ucar_build_packet(plain, sizeof(plain), &hdr, body, body_len, &plain_len);
    if (rc != ICCOA_OK) return rc;
    rc = iccoa_ucar_encrypt_message(phone_crypto, session_key, plain, plain_len,
                                    enc, sizeof(enc), &enc_len);
    if (rc != ICCOA_OK) return rc;
    phone_send_mux_frame(pipe, ch, enc, enc_len);
    return ICCOA_OK;
}

/* Verify that phone receives a 20B unencrypted ACK(cat=7, msg_type=2, fmt=0, method=0, seq=expect_seq) */
static bool phone_expect_ack(mock_aoa_pipe_t *pipe, uint32_t expect_ch, uint32_t expect_seq) {
    uint32_t ch = 0;
    uint8_t buf[256];
    size_t len = 0;
    if (!phone_recv_mux_frame(pipe, &ch, buf, sizeof(buf), &len)) return false;
    if (ch != expect_ch || len != ICCOA_UCAR_HEADER_SIZE) return false;
    iccoa_ucar_header_t h;
    if (iccoa_ucar_unpack_header(buf, &h) != ICCOA_OK) return false;
    return h.total_len == 20u &&
           h.category == ICCOA_CAT_ACK &&
           h.msg_type == ICCOA_MSG_RES &&
           h.data_format == ICCOA_FMT_RAW &&
           h.method == 0u &&
           h.seq == expect_seq;
}

/* ============================================================================
 * 5. Suite 1: USB Device / Mass Storage SSD Protection & AOA Interface Filter
 * ============================================================================ */

static void test_suite_usb_filters_and_aoa_serial(void) {
    /* Samsung S26 Ultra (0x04E8:0x6860, MTP 0x06 + Vendor ADB 0xFF) -> MUST probe */
    uint8_t s26u_ifaces[2] = { 0x06u, 0xFFu };
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_SAMSUNG));
    CHECK(iccoa_usb_should_probe_aoa(0x04E8u, 0x6860u, 0x00u, s26u_ifaces, 2));

    /* Samsung T7 SSD / USB Flash Drive (0x04E8:0x4001, pure class 0x08) -> MUST SKIP! */
    uint8_t ssd_ifaces[1] = { 0x08u };
    CHECK(!iccoa_usb_should_probe_aoa(0x04E8u, 0x4001u, 0x00u, ssd_ifaces, 1));
    CHECK(!iccoa_usb_should_probe_aoa(0x04E8u, 0x61F5u, 0x08u, ssd_ifaces, 1));
    /* P0-3 regression: dev_class==0 with unknown/empty interface list MUST NOT blindly probe! */
    CHECK(!iccoa_usb_should_probe_aoa(0x04E8u, 0x4001u, 0x00u, NULL, 0));
    CHECK(!iccoa_usb_should_probe_aoa(0x04E8u, 0x6860u, 0x00u, NULL, 0));

    /* Apple iPhone CarPlay (0x05AC), Huawei HiCar (0x12D1), Honor HiCar (0x339B) & USB Hubs (0x09) -> MUST NEVER probe! */
    uint8_t hicar_ncm_ifaces[3] = { 0x02u, 0x0Au, 0xFFu };
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_APPLE));
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HUAWEI));
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HONOR_HICAR));
    CHECK(!iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_SAMSUNG));
    CHECK(!iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HONOR));
    CHECK(!iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HONOR_NEW));
    CHECK(!iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_APPLE));
    CHECK(!iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HUAWEI));
    CHECK(!iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR_HICAR));
    CHECK(!iccoa_usb_should_probe_aoa(0x05ACu, 0x12A8u, 0x00u, s26u_ifaces, 2));
    CHECK(!iccoa_usb_should_probe_aoa(0x12D1u, 0x107Eu, 0x00u, s26u_ifaces, 2));
    CHECK(!iccoa_usb_should_probe_aoa(0x12D1u, 0x107Eu, 0xEFu, hicar_ncm_ifaces, 3));
    CHECK(!iccoa_usb_should_probe_aoa(0x339Bu, 0x107Eu, 0x00u, s26u_ifaces, 2));
    CHECK(!iccoa_usb_should_probe_aoa(0x339Bu, 0x107Eu, 0xEFu, hicar_ncm_ifaces, 3));
    CHECK(!iccoa_usb_should_probe_aoa(0x04E8u, 0x1234u, 0x09u, NULL, 0));

    /* v1.9.3 P0 regression: portable AOA probe scheduler itself strictly rejects 0x05AC/0x12D1/0x339B */
    {
        iccoa_aoa_probe_sched_t ig_sched;
        iccoa_aoa_probe_schedule_init(&ig_sched, 400u, 5000u, 5u);
        iccoa_aoa_probe_dev_id_t huawei_dev = { 1, 2, 1, ICCOA_USB_VID_HUAWEI, 0x107Eu, 0xFF, 0x00, 0x00, 1, 0, 0 };
        iccoa_aoa_probe_dev_id_t honor_hc   = { 1, 3, 1, ICCOA_USB_VID_HONOR_HICAR, 0x107Eu, 0xFF, 0x00, 0x00, 1, 0, 0 };
        iccoa_aoa_probe_dev_id_t apple_dev  = { 1, 4, 1, ICCOA_USB_VID_APPLE, 0x12A8u, 0xFF, 0x00, 0x00, 1, 0, 0 };
        bool is_new_ig = true;
        CHECK(iccoa_aoa_probe_schedule_enqueue(&ig_sched, &huawei_dev, 1000u, &is_new_ig) == ICCOA_ERR_UNSUPPORTED);
        CHECK(!is_new_ig);
        CHECK(iccoa_aoa_probe_schedule_enqueue(&ig_sched, &honor_hc,   1001u, &is_new_ig) == ICCOA_ERR_UNSUPPORTED);
        CHECK(!is_new_ig);
        CHECK(iccoa_aoa_probe_schedule_enqueue(&ig_sched, &apple_dev,  1002u, &is_new_ig) == ICCOA_ERR_UNSUPPORTED);
        CHECK(!is_new_ig);
        CHECK(iccoa_aoa_probe_schedule_pending_count(&ig_sched) == 0u);
    }

    /* Other ICCOA Android OEMs (incl. Honor 0x29A9 & New Honor 0x351D) -> supported */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_GOOGLE));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_OPPO));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_ONEPLUS));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_REALME));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_XIAOMI));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_VIVO));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_MEIZU));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR_NEW));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_ZTE));
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_LENOVO));
    CHECK(iccoa_usb_should_probe_aoa(ICCOA_USB_VID_HONOR,     0x1001u, 0x00u, s26u_ifaces, 2));
    CHECK(iccoa_usb_should_probe_aoa(ICCOA_USB_VID_HONOR_NEW, 0x1001u, 0x00u, s26u_ifaces, 2));

    /* AOA re-enumerated VID/PID & strict Interface 0 (0xFF/0xFF/0x00) claim check */
    CHECK(iccoa_usb_is_aoa_device(0x18D1u, 0x2D00u));
    CHECK(iccoa_usb_is_aoa_device(0x18D1u, 0x2D01u));
    CHECK(iccoa_usb_is_aoa_device(0x18D1u, 0x2D04u));
    CHECK(iccoa_usb_is_aoa_device(0x18D1u, 0x2D05u));
    CHECK(!iccoa_usb_is_aoa_device(0x04E8u, 0x6860u));

    /* Interface 0 AOA = 0xFF/0xFF/0x00 -> CLAIM; Interface 1 ADB = 0xFF/0x42/0x01 -> REJECT! */
    CHECK(iccoa_usb_is_aoa_data_interface(0xFFu, 0xFFu, 0x00u));
    CHECK(!iccoa_usb_is_aoa_data_interface(0xFFu, 0x42u, 0x01u));
    CHECK(!iccoa_usb_is_aoa_data_interface(0x01u, 0x01u, 0x00u));

    /* AOA serial string check: >=6 semicolon fields and model_id >= 8 chars */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    char serial[256];
    int slen = iccoa_config_format_aoa_serial(&cfg, serial, sizeof(serial));
    CHECK(slen > 20);
    CHECK(strlen(cfg.model_id) >= 8u);
    int semis = 0;
    for (int i = 0; i < slen; i++) {
        if (serial[i] == ';') semis++;
    }
    CHECK(semis >= 5);
}

/* ============================================================================
 * 6. Suite 2: Full SM-S9480 S26U E2E Session (Non-Hardcoded Dynamic Channels!)
 * ============================================================================ */

static void test_suite_e2e_s26u_full_session_and_quick_reconnect(void) {
    /* Non-hardcoded dynamic channel IDs for peer-assigned channels (AUTH=12, RTP=9);
     * server-announced CONTROL/RTSP/UIBC/MEDIA/SENSOR get dynamically allocated by car! */
    const uint32_t CH_AUTH = 12u; /* standard was 7 */
    const uint32_t CH_RTP  = 9u;  /* standard was 4 */
    uint32_t ch_ctrl   = 0u;
    uint32_t ch_rtsp   = 0u;
    uint32_t ch_uibc   = 0u;
    uint32_t ch_media  = 0u;
    uint32_t ch_sensor = 0u;

    /* Temporary test directory & files */
    const char *persist_dir = "build/test_s26u_persist";
    const char *hud_path    = "build/test_s26u_cluster_cp.state";
    const char *bridge_path = "build/test_s26u_bridge.state";
    const char *flag_n59    = "build/test_s26u_native59_enable";
    const char *flag_vact   = "build/test_s26u_video_active";
    const char *flag_icpt   = "build/test_s26u_probe_intercept";
    const char *flag_reqhb  = "build/test_s26u_require_hb";
    const char *flag_quiet  = "build/test_s26u_probe_quiet";

#ifdef _WIN32
    (void)_mkdir("build");
    (void)_mkdir(persist_dir);
#else
    (void)mkdir("build", 0755);
    (void)mkdir(persist_dir, 0755);
#endif
    /* Clean old persistence files so Run 1 is guaranteed FIRST pairing */
    remove("build/test_s26u_persist/car_id.bin");
    remove("build/test_s26u_persist/car_key.bin");
    remove("build/test_s26u_persist/peers.bin");
    remove(hud_path);
    remove(bridge_path);
    remove(flag_n59);
    remove(flag_vact);
    remove(flag_icpt);
    remove(flag_reqhb);
    remove(flag_quiet);

    /* Create simulated S26U phone long-term identity key */
    iccoa_crypto_ctx_t phone_crypto;
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);
    iccoa_p256_keypair_t phone_auth_kp;
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_auth_kp) == ICCOA_OK);
    const uint8_t phone_id[] = "SM-S9480-CHC-3.2.00.38";
    const size_t  phone_id_len = sizeof(phone_id) - 1u;

    uint8_t saved_car_pub[ICCOA_P256_PUB_RAW_LEN];
    memset(saved_car_pub, 0, sizeof(saved_car_pub));

    /* ======================================================================
     * PHASE 1: First-Time Pairing + Full S26U Protocol Exercise + Disconnect(23)
     * ====================================================================== */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", persist_dir);

        iccoa_crypto_ctx_t car_crypto;
        CHECK(iccoa_crypto_init(&car_crypto, persist_dir) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

        iccoa_nvdec_t *nvdec = iccoa_nvdec_create(NULL);
        CHECK(nvdec != NULL);

        iccoa_audio_config_t au_cfg;
        memset(&au_cfg, 0, sizeof(au_cfg));
        au_cfg.start_worker = 0; /* deterministic mixer_pull in host test */
        iccoa_audio_t *audio = iccoa_audio_create(&au_cfg);
        CHECK(audio != NULL);

        iccoa_vehicle_config_t veh_cfg;
        memset(&veh_cfg, 0, sizeof(veh_cfg));
        veh_cfg.hud_state_path    = hud_path;
        veh_cfg.bridge_state_path = bridge_path;
        iccoa_vehicle_t *vehicle = iccoa_vehicle_create(&veh_cfg);
        CHECK(vehicle != NULL);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                    = &cfg;
        sopts.crypto                 = &car_crypto;
        sopts.nvdec                  = nvdec;
        sopts.audio                  = audio;
        sopts.vehicle                = vehicle;
        sopts.flag_native59_path     = flag_n59;
        sopts.flag_video_active_path = flag_vact;
        sopts.flag_intercept_path    = flag_icpt;
        sopts.flag_require_hb_path   = flag_reqhb;
        sopts.flag_quiet_path        = flag_quiet;
        sopts.usb_idle_timeout_ms    = 12000u;
        sopts.heartbeat_ms           = 2000u;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);

        /* Step 1 (EXACT S26U LK6/a.c() pre-AUTH sequence + strict P1 timing guard!):
         * Phone announces 7236(RTSP) and 4321(UIBC) with sockType=SERVER(1), ch=-1 BEFORE AUTH.
         * Car MUST:
         *   1) Defer 7236 & 4321 (MUST NOT emit sockType=CLIENT(2) before AUTH + CONTROL(57219)!)
         *   2) Request AUTH(57209) FIRST, then RTP(15550) SECOND (2 separate Bulk OUTs per frame!) */
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        phone_send_ch1_create(&pipe, ICCOA_PORT_UIBC, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(sess);

        iccoa_mux_t *mux = iccoa_session_get_mux(sess);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == true);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_RTSP) == 0u);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_UIBC) == 0u);

        /* Verify car sent ONLY AUTH(57209) then RTP(15550) — NEVER premature 7236/4321 CLIENT(2)! */
        int pre_auth_ports[4] = {0};
        int pre_auth_cnt = 0;
        for (;;) {
            uint32_t ch = 0;
            uint8_t buf[64];
            size_t len = 0;
            if (!phone_recv_mux_frame(&pipe, &ch, buf, sizeof(buf), &len)) break;
            CHECK(ch == ICCOA_MUX_CH_CONTROL_MUX && len == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(buf, &m) == ICCOA_OK);
            /* STRICT P1 ASSERTION: sending 7236/4321 sockType=CLIENT(2) pre-AUTH kills S26U LK6/e! */
            CHECK(!(m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT &&
                    (m.port == ICCOA_PORT_RTSP || m.port == ICCOA_PORT_UIBC)));
            CHECK(m.channel_id == -1 && m.socket_type == ICCOA_MUX_SOCK_TYPE_SERVER);
            CHECK(pre_auth_cnt < 4);
            pre_auth_ports[pre_auth_cnt++] = (int)m.port;
        }
        CHECK(pre_auth_cnt == 2);
        CHECK(pre_auth_ports[0] == ICCOA_PORT_AUTH); /* 57209 MUST precede 15550! */
        CHECK(pre_auth_ports[1] == ICCOA_PORT_RTP);
        CHECK(pipe.car_to_phone.truncation_errors == 0u);

        /* Phone unlocks LK6/d.a barrier -> CarAuthClient connects 57209 -> phone assigns dynamic CH_AUTH=12 */
        phone_send_ch1_create(&pipe, ICCOA_PORT_AUTH, (int32_t)CH_AUTH, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_AUTH) == CH_AUTH);
        /* Still NO premature 7236/4321 CLIENT(2) emitted! */
        CHECK(pipe.car_to_phone.count == 0u);

        /* Step 2: S26U First-Time Pairing AUTH (version=1793, workModes=781!) */
        iccoa_p256_keypair_t phone_eph;
        uint8_t phone_nonce[ICCOA_NONCE_LEN];
        CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_eph) == ICCOA_OK);
        CHECK(iccoa_crypto_random(&phone_crypto, phone_nonce, sizeof(phone_nonce)) == ICCOA_OK);

        iccoa_pb_auth_request_t areq;
        memset(&areq, 0, sizeof(areq));
        areq.version        = ICCOA_PROTO_VER_1_7; /* 1793 (S26U 3.2.00.38!) */
        areq.has_work_modes = true;
        areq.work_modes     = 781;                 /* 0x030D (S26U 3.2.00.38!) */
        memcpy(areq.auth_pk, phone_auth_kp.pub, ICCOA_P256_PUB_RAW_LEN);
        areq.auth_pk_len = ICCOA_P256_PUB_RAW_LEN;
        CHECK(iccoa_crypto_pin_hmac((const uint8_t *)cfg.usb_pin, strlen(cfg.usb_pin),
                                    phone_nonce, sizeof(phone_nonce),
                                    phone_auth_kp.pub, ICCOA_P256_PUB_RAW_LEN,
                                    areq.auth_pk_hmac) == ICCOA_OK);
        areq.auth_pk_hmac_len = ICCOA_HMAC_LEN;
        memcpy(areq.agreement_pk, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
        areq.agreement_pk_len = ICCOA_P256_PUB_RAW_LEN;
        uint8_t psign[ICCOA_P256_PUB_RAW_LEN + ICCOA_NONCE_LEN];
        memcpy(psign, phone_eph.pub, ICCOA_P256_PUB_RAW_LEN);
        memcpy(psign + ICCOA_P256_PUB_RAW_LEN, phone_nonce, ICCOA_NONCE_LEN);
        CHECK(iccoa_crypto_ecdsa_sign(&phone_crypto, &phone_auth_kp, psign, sizeof(psign),
                                      areq.agreement_pk_sig, sizeof(areq.agreement_pk_sig),
                                      &areq.agreement_pk_sig_len) == ICCOA_OK);
        memcpy(areq.random, phone_nonce, ICCOA_NONCE_LEN);
        areq.random_len = ICCOA_NONCE_LEN;
        memcpy(areq.id, phone_id, phone_id_len);
        areq.id_len = phone_id_len;
        snprintf(areq.model, sizeof(areq.model), "SM-S9480");
        areq.user_confirmed = true;

        uint8_t pb_buf[1024], pkt_buf[1100];
        size_t pb_len = 0, pkt_len = 0;
        CHECK(iccoa_pb_encode_auth_request(&areq, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        iccoa_ucar_header_t ahdr;
        memset(&ahdr, 0, sizeof(ahdr));
        ahdr.seq = 101u; ahdr.timestamp = 1765000000u; ahdr.source = ICCOA_SRC_PHONE;
        ahdr.data_format = ICCOA_FMT_PB3; ahdr.msg_type = ICCOA_MSG_REQ;
        ahdr.category = ICCOA_CAT_AUTH; ahdr.method = ICCOA_AUTH_METHOD_REQUEST;
        CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
        phone_send_mux_frame(&pipe, CH_AUTH, pkt_buf, pkt_len);
        drain_car_poll(sess);

        /* Phone receives AUTH_RESPONSE on dynamic channel CH_AUTH (12) */
        uint32_t rch = 0;
        uint8_t rbuf[2048];
        size_t rlen = 0;
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
        CHECK(rch == CH_AUTH && rlen > 20u);
        iccoa_ucar_header_t rhdr;
        CHECK(iccoa_ucar_unpack_header(rbuf, &rhdr) == ICCOA_OK);
        CHECK(rhdr.category == ICCOA_CAT_AUTH && rhdr.method == ICCOA_AUTH_METHOD_RESPONSE);

        iccoa_pb_auth_response_t ares;
        CHECK(iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &ares) == ICCOA_OK);
        /* Verify S26U 3.2.00.38 guardrails! */
        CHECK(ares.version == ICCOA_PROTO_VER_1_5); /* 1281 */
        CHECK(ares.result == ICCOA_AUTH_RES_OK);
        CHECK(ares.has_work_modes && ares.work_modes == 1); /* NORMAL_CAST only, never 781! */
        CHECK(ares.has_screen_info && strcmp(ares.screen_info, "1664_736_240") == 0);
        CHECK(ares.auth_pk_len == ICCOA_P256_PUB_RAW_LEN);
        memcpy(saved_car_pub, ares.auth_pk, ICCOA_P256_PUB_RAW_LEN);

        /* Phone verifies car's PIN HMAC & ECDSA signature, derives identical 16B session_key */
        uint8_t nonce_pair[64], pk_pair[128], exp_car_hmac[32];
        memcpy(nonce_pair, ares.random, 32);
        memcpy(nonce_pair + 32, phone_nonce, 32);
        memcpy(pk_pair, ares.auth_pk, 64);
        memcpy(pk_pair + 64, phone_auth_kp.pub, 64);
        CHECK(iccoa_crypto_pin_hmac((const uint8_t *)cfg.usb_pin, strlen(cfg.usb_pin),
                                    nonce_pair, 64, pk_pair, 128, exp_car_hmac) == ICCOA_OK);
        CHECK(iccoa_crypto_ct_equal(exp_car_hmac, ares.auth_pk_hmac, 32));

        uint8_t car_signed[192];
        memcpy(car_signed + 0,   ares.agreement_pk, 64);
        memcpy(car_signed + 64,  phone_eph.pub,     64);
        memcpy(car_signed + 128, ares.random,       32);
        memcpy(car_signed + 160, phone_nonce,       32);
        CHECK(iccoa_crypto_ecdsa_verify(ares.auth_pk, car_signed, 192,
                                        ares.agreement_pk_sig, ares.agreement_pk_sig_len) == ICCOA_OK);

        uint8_t shared[32], session_key[16];
        CHECK(iccoa_crypto_ecdh_shared(&phone_crypto, &phone_eph, ares.agreement_pk, shared) == ICCOA_OK);
        CHECK(iccoa_crypto_derive_session_key(shared, phone_nonce, ares.random, session_key) == ICCOA_OK);

        /* Phone sends AuthConfirm(cipher = AES-GCM("S26U;3.2.00.38")) */
        const char *cinfo = "SM-S9480;3.2.00.38;USB";
        uint8_t gcm_out[256];
        size_t gcm_len = 0;
        CHECK(iccoa_gcm_encrypt_payload(&phone_crypto, session_key,
                                        (const uint8_t *)cinfo, strlen(cinfo),
                                        gcm_out, sizeof(gcm_out), &gcm_len) == ICCOA_OK);
        iccoa_pb_auth_confirm_t acfm = { gcm_out, gcm_len };
        CHECK(iccoa_pb_encode_auth_confirm(&acfm, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        ahdr.seq = 102u; ahdr.msg_type = ICCOA_MSG_SEND; ahdr.method = ICCOA_AUTH_METHOD_CONFIRM;
        CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
        phone_send_mux_frame(&pipe, CH_AUTH, pkt_buf, pkt_len);
        drain_car_poll(sess);

        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.auth_confirmed && !st.was_quick_reconnect && st.negotiated_work_modes == 1);
        /* Even right after AUTH_CONFIRM, 7236/4321 remain deferred until phone LY6/e.a() sends CONTROL(57219)! */
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == true);

        /* Step 2b (Post-AUTH LY6/e.a() binds 57219/7236/4321 -> phone announces CONTROL 57219 SERVER(1)):
         * Car MUST reply CONTROL(57219, ch=2, CLIENT=2) and IMMEDIATELY activate 7236(ch=3) & 4321(ch=5)! */
        phone_send_ch1_create(&pipe, ICCOA_PORT_CONTROL, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);

        for (int idx = 0; idx < 3; idx++) {
            uint32_t c1 = 0;
            uint8_t cbuf[64];
            size_t clen = 0;
            CHECK(phone_recv_mux_frame(&pipe, &c1, cbuf, sizeof(cbuf), &clen));
            CHECK(c1 == ICCOA_MUX_CH_CONTROL_MUX && clen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(cbuf, &m) == ICCOA_OK);
            CHECK(m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT);
            if (idx == 0) {
                CHECK(m.port == ICCOA_PORT_CONTROL && m.channel_id == 2 && m.msg_type == ICCOA_MUX_MSG_TYPE_UCAR);
                ch_ctrl = (uint32_t)m.channel_id;
            } else if (idx == 1) {
                CHECK(m.port == ICCOA_PORT_RTSP && m.channel_id == 3 && m.msg_type == ICCOA_MUX_MSG_TYPE_RAW);
                ch_rtsp = (uint32_t)m.channel_id;
            } else {
                CHECK(m.port == ICCOA_PORT_UIBC && m.channel_id == 5 && m.msg_type == ICCOA_MUX_MSG_TYPE_RAW);
                ch_uibc = (uint32_t)m.channel_id;
            }
        }
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == false);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == false);

        /* Phone LL6/a.onServerBound() announces MEDIA(57229) & SENSOR(57239) SERVER(1) -> immediate CLIENT(2) */
        phone_send_ch1_create(&pipe, ICCOA_PORT_MEDIA,  -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        phone_send_ch1_create(&pipe, ICCOA_PORT_SENSOR, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        /* Also test <8B payload wire-padding frame (3 bytes -> padded to 8B on wire, no desync!) */
        uint8_t tiny3[3] = { 'A', 'B', 'C' };
        phone_send_mux_frame(&pipe, ch_uibc, tiny3, 3u);
        drain_car_poll(sess);

        for (int idx = 0; idx < 2; idx++) {
            uint32_t c1 = 0;
            uint8_t cbuf[64];
            size_t clen = 0;
            CHECK(phone_recv_mux_frame(&pipe, &c1, cbuf, sizeof(cbuf), &clen));
            CHECK(c1 == ICCOA_MUX_CH_CONTROL_MUX && clen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(cbuf, &m) == ICCOA_OK);
            CHECK(m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT);
            if (m.port == ICCOA_PORT_MEDIA)  ch_media  = (uint32_t)m.channel_id;
            if (m.port == ICCOA_PORT_SENSOR) ch_sensor = (uint32_t)m.channel_id;
        }
        CHECK(ch_media == 6u && ch_sensor == 8u);

        /* Step 3: GetUCarConfigRequest(24) -> verify isSupportHevc=false, 1664x736@30fps */
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_GET_UCAR_CONFIG_REQ,
                                  ICCOA_FMT_PB3, ICCOA_MSG_REQ, 201u, NULL, 0u) == ICCOA_OK);
        drain_car_poll(sess);

        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
        CHECK(rch == ch_ctrl);
        uint8_t dec[2048];
        size_t dec_len = 0;
        CHECK(iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK);
        CHECK(iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK);
        CHECK(rhdr.method == ICCOA_CTRL_GET_UCAR_CONFIG_RES && rhdr.seq == 201u);
        iccoa_pb_get_ucar_config_res_t ucfg;
        CHECK(iccoa_pb_decode_get_ucar_config_res(dec + 20u, dec_len - 20u, &ucfg) == ICCOA_OK);
        CHECK(ucfg.video_display_width == 1664 && ucfg.video_display_height == 736);
        CHECK(ucfg.dpi == 240 && ucfg.fps == 30);
        CHECK(ucfg.has_is_support_hevc && ucfg.is_support_hevc == false);

        /* Step 4: SEND_SYNC(3) NotifyNavigationInfo(11) -> 20B unencrypted ACK + HUD file! */
        iccoa_pb_notify_nav_info_t nav;
        memset(&nav, 0, sizeof(nav));
        nav.is_navigating = true;
        snprintf(nav.distance, sizeof(nav.distance), "350");
        snprintf(nav.distance_unit, sizeof(nav.distance_unit), "m");
        snprintf(nav.operation, sizeof(nav.operation), "左转");
        snprintf(nav.where, sizeof(nav.where), "长安街");
        snprintf(nav.title1, sizeof(nav.title1), "建国门内大街");
        static const uint8_t fake_icon[4] = { 0x89, 0x50, 0x4E, 0x47 };
        nav.direction_icon = fake_icon;
        nav.direction_icon_len = sizeof(fake_icon);
        CHECK(iccoa_pb_encode_notify_nav_info(&nav, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_NAVIGATION_INFO,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 202u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);

        /* Mandatory 20B unencrypted ACK for SEND_SYNC seq=202! */
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 202u));
        CHECK(file_exists(hud_path));
        FILE *hfp = fopen(hud_path, "rb");
        CHECK(hfp != NULL);
        char hud_txt[1024];
        size_t hn = fread(hud_txt, 1, sizeof(hud_txt) - 1u, hfp);
        fclose(hfp);
        hud_txt[hn] = '\0';
        CHECK(strstr(hud_txt, "route_state:n:1") != NULL);
        CHECK(strstr(hud_txt, "dist_to_maneuver:n:350") != NULL);
        CHECK(strstr(hud_txt, "source_name:s:ICCOA CarLink") != NULL);
        CHECK(strstr(hud_txt, "slot_0_road:s:长安街") != NULL);
        CHECK(strstr(hud_txt, "slot_0_description:s:左转") != NULL);

        /* Step 5: SEND_SYNC(3) NotifyPhoneState(9) -> v1.8 data-driven call arbitration */
        iccoa_pb_notify_phone_state_t pst;
        memset(&pst, 0, sizeof(pst));
        pst.cs = ICCOA_CALL_RINGING;
        pst.is_wechat_qq_call = false;
        CHECK(iccoa_pb_encode_notify_phone_state(&pst, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_PHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 203u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 203u));
        /* Mode A (no vehicle HFP conn): MUST NOT blindly mute USB call audio! */
        CHECK(iccoa_audio_is_phone_call_active(audio) == false);
        /* Mode B (vehicle reports BT HFP activeConn=104): immediately pauses ALSA without releasing 167 */
        iccoa_vehicle_status_t hfp_st;
        memset(&hfp_st, 0, sizeof(hfp_st));
        hfp_st.effective_night = -1;
        hfp_st.active_conn     = 104;
        hfp_st.active_ent_conn = 167;
        iccoa_session_on_vehicle_status(sess, &hfp_st);
        CHECK(iccoa_audio_is_phone_call_active(audio) == true);

        pst.cs = ICCOA_CALL_IDLE;
        CHECK(iccoa_pb_encode_notify_phone_state(&pst, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_PHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 204u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 204u));
        /* Vehicle exits HFP back to 167 -> audio immediately unpaused */
        hfp_st.active_conn = 167;
        iccoa_session_on_vehicle_status(sess, &hfp_st);
        CHECK(iccoa_audio_is_phone_call_active(audio) == false);

        /* Step 6: SEND_SYNC(3) NotifyMicrophoneState(6) -> RAW(0) AUDIO(4) Method=9 uplink! */
        iccoa_pb_notify_mic_state_t mst = { true, 16000, ICCOA_CH_MONO, ICCOA_ENC_PCM_16BIT };
        CHECK(iccoa_pb_encode_notify_mic_state(&mst, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MICROPHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 205u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 205u));

        uint8_t mic_pcm[320];
        for (size_t i = 0; i < sizeof(mic_pcm); i++) mic_pcm[i] = (uint8_t)(i ^ 0x5Au);
        CHECK(iccoa_session_push_mic_pcm(sess, mic_pcm, sizeof(mic_pcm)) == ICCOA_OK);

        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
        CHECK(rch == ch_media);
        CHECK(iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK);
        CHECK(iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK);
        CHECK(rhdr.data_format == ICCOA_FMT_RAW);   /* 0 */
        CHECK(rhdr.category == ICCOA_CAT_AUDIO);    /* 4 */
        CHECK(rhdr.method == ICCOA_AUDIO_MICROPHONE); /* 9 */
        CHECK(dec_len == 20u + sizeof(mic_pcm));
        CHECK(memcmp(dec + 20u, mic_pcm, sizeof(mic_pcm)) == 0);

        mst.state = false;
        CHECK(iccoa_pb_encode_notify_mic_state(&mst, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MICROPHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 206u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);

        /* Step 7: Full WFD RTSP M1 - M7 Handshake on activated RTSP channel ch_rtsp (3) */
        const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
        drain_car_poll(sess);

        /* Receive M1 200 OK and M2 OPTIONS */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(rch == ch_rtsp && strstr((char *)rbuf, "200 OK") != NULL && strstr((char *)rbuf, "org.wfa.wfd1.0") != NULL);

        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(rch == ch_rtsp && strncmp((char *)rbuf, "OPTIONS * RTSP/1.0", 18) == 0);

        /* Phone replies M2 200 OK + sends M3 GET_PARAMETER */
        const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, TEARDOWN\r\n\r\n";
        const char *m3_body = "wfd_car_display_mode\r\nwfd_video_formats\r\nwfd_audio_codecs\r\nwfd_uibc_capability\r\n";
        char m3[320];
        snprintf(m3, sizeof(m3),
                 "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m3_body), m3_body);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m3, strlen(m3));
        drain_car_poll(sess);

        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(rch == ch_rtsp);
        CHECK(strstr((char *)rbuf, "wfd_car_display_mode: mode=0;display=1664:736;dpi=240;fps=30") != NULL);
        CHECK(strstr((char *)rbuf, "wfd_video_formats: 28 00 03 7F FFFFFFFF FFFFFFFF FFFFFFFF 00 0000 0000 00 none none") != NULL);
        CHECK(strstr((char *)rbuf, "wfd_audio_codecs: AAC 0000000F 00") != NULL);
        CHECK(strstr((char *)rbuf, "LPCM") == NULL); /* STRICT: no WFD LPCM! */
        CHECK(strstr((char *)rbuf, "MultiTouch") != NULL);
        CHECK(strstr((char *)rbuf, "uibc_encrypted=false") != NULL);
        /* v1.3 P0-RTSP-1: MUST omit ovm_control_capability (libheycastcore @ 0x6fa68 checks key presence only!) */
        CHECK(strstr((char *)rbuf, "ovm_control_capability") == NULL);

        /* Phone sends M4 SET_PARAMETER + M5 trigger SETUP */
        const char *m4_body = "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n";
        char m4[256];
        snprintf(m4, sizeof(m4),
                 "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m4_body), m4_body);
        const char *m5_body = "wfd_trigger_method: SETUP\r\n";
        char m5[256];
        snprintf(m5, sizeof(m5),
                 "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\nContent-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m5_body), m5_body);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m4, strlen(m4));
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5, strlen(m5));
        drain_car_poll(sess);

        /* Receive M4 200 OK, M5 200 OK, and M6 SETUP (client_port=15550) */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        CHECK(rch == ch_rtsp && strstr((char *)rbuf, "200 OK") != NULL);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        CHECK(rch == ch_rtsp && strstr((char *)rbuf, "200 OK") != NULL);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(rch == ch_rtsp && strncmp((char *)rbuf, "SETUP rtsp://127.0.0.1/wfd1.0/streamid=0", 40) == 0);
        CHECK(strstr((char *)rbuf, "client_port=15550") != NULL);

        /* Phone replies M6 200 OK -> libheycastcore connects 15550 -> phone assigns dynamic CH_RTP=9! */
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTP, (int32_t)CH_RTP, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
        const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: S26U_9480;timeout=60\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
        drain_car_poll(sess);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_RTP) == CH_RTP);

        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(rch == ch_rtsp && strncmp((char *)rbuf, "PLAY ", 5) == 0 && strstr((char *)rbuf, "Session: S26U_9480") != NULL);

        const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: S26U_9480\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
        drain_car_poll(sess);

        iccoa_session_get_stats(sess, &st);
        CHECK(st.rtsp_playing && st.state == ICCOA_SESS_STREAMING);

        /* Step 8: RTP (15550, dynamic CH_RTP=9) + MPEG-TS H.264(PES len=0 + AUD) + 4x ADTS AAC + MEDIA 16kHz TTS dual-bus mix */
        uint8_t ts_stream[188 * 6];
        size_t ts_off = 0;

        /* PAT -> PMT PID 0x0100 */
        uint8_t pat[17] = {
            0x00, 0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00,
            0x00, 0x01, 0xE1, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        build_ts_packet(ts_stream + ts_off, 0x0000u, 1, 0, pat, sizeof(pat));
        ts_off += 188u;

        /* PMT -> Video H.264 (0x1B) on custom PID 0x0200, Audio ADTS AAC (0x0F) on custom PID 0x0201 */
        uint8_t pmt[27] = {
            0x00, 0x02, 0xB0, 0x17, 0x00, 0x01, 0xC1, 0x00, 0x00,
            0xE2, 0x00, 0xF0, 0x00,
            0x1B, 0xE2, 0x00, 0xF0, 0x00,
            0x0F, 0xE2, 0x01, 0xF0, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        build_ts_packet(ts_stream + ts_off, 0x0100u, 1, 0, pmt, sizeof(pmt));
        ts_off += 188u;

        /* Video PES (PES_packet_length == 0!) containing Annex-B SPS + PPS + IDR (no trailing AUD) */
        const uint8_t vid_pes[] = {
            0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, /* len == 0 unbounded! */
            0x80, 0x80, 0x05, 0x21, 0x00, 0x01, 0x00, 0x01, /* PTS */
            0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x28, 0xD9, 0x00, 0x78, 0x02, /* SPS */
            0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80,                         /* PPS */
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0                    /* IDR */
        };
        build_ts_packet(ts_stream + ts_off, 0x0200u, 1, 0, vid_pes, sizeof(vid_pes));
        ts_off += 188u;

        /* Audio PES containing 4 concatenated ISO 14496-3 48kHz stereo ADTS AAC frames! */
        uint8_t aud_pes[512];
        size_t ap = 0;
        aud_pes[ap++] = 0x00; aud_pes[ap++] = 0x00; aud_pes[ap++] = 0x01; aud_pes[ap++] = 0xC0;
        size_t len_pos = ap;
        aud_pes[ap++] = 0x00; aud_pes[ap++] = 0x00;
        aud_pes[ap++] = 0x80; aud_pes[ap++] = 0x80; aud_pes[ap++] = 0x05;
        aud_pes[ap++] = 0x21; aud_pes[ap++] = 0x00; aud_pes[ap++] = 0x01; aud_pes[ap++] = 0x00; aud_pes[ap++] = 0x01;
        for (int f = 0; f < 4; f++) {
            size_t flen = build_adts_aac_48k_stereo(aud_pes + ap, sizeof(aud_pes) - ap,
                                                    160u, (uint8_t)(0x10u + f), f);
            CHECK(flen >= 7u);
            ap += flen;
        }
        uint16_t aud_pes_len = (uint16_t)(ap - 6u);
        iccoa_wr_be16(aud_pes + len_pos, aud_pes_len);
        build_ts_packet(ts_stream + ts_off, 0x0201u, 1, 0, aud_pes, ap);
        ts_off += 188u;

        uint8_t rtp_tcp[1024];
        size_t rtp_tcp_len = wrap_rtp_tcp(rtp_tcp, sizeof(rtp_tcp), 1u, 90000u, 0 /* M=0 first */, ts_stream, ts_off);
        CHECK(rtp_tcp_len > 0);
        phone_send_mux_frame(&pipe, CH_RTP, rtp_tcp, rtp_tcp_len);
        drain_car_poll(sess);

        /* P0-4 regression: ALL 5 VWICCOABridge coordination flags MUST be armed on video start! */
        CHECK(file_exists(flag_n59));
        CHECK(file_exists(flag_vact));
        CHECK(file_exists(flag_icpt));
        CHECK(file_exists(flag_reqhb));
        CHECK(file_exists(flag_quiet));

        /* Video bytes streamed immediately with zero buffering, SPS+PPS cached! */
        iccoa_nvdec_stats_t nvst;
        iccoa_nvdec_get_stats(nvdec, &nvst);
        CHECK(nvst.bytes_fed > 0 && nvst.cached_sps_len > 0 && nvst.cached_pps_len > 0);

        /* v1.5 P0-1 regression: 150ms idle AUD fallback MUST NOT prematurely chop slices at +10ms/+100ms,
         * and triggers cleanly at >= 150ms! */
        uint64_t t_idle_base = iccoa_monotonic_ms();
        CHECK(iccoa_session_tick(sess, t_idle_base + 10u) == ICCOA_OK);
        CHECK(iccoa_session_tick(sess, t_idle_base + 100u) == ICCOA_OK);
        iccoa_nvdec_get_stats(nvdec, &nvst);
        CHECK(nvst.aud_flushes == 0u);
        CHECK(iccoa_session_tick(sess, t_idle_base + 165u) == ICCOA_OK);
        iccoa_nvdec_get_stats(nvdec, &nvst);
        CHECK(nvst.aud_flushes >= 1u);

        /* P0-4 regression: 5-tap panic disarm removes probe_intercept; 1s heartbeat MUST NOT recreate it! */
        CHECK(remove(flag_icpt) == 0);
        CHECK(!file_exists(flag_icpt));
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1200u) == ICCOA_OK);
        CHECK(file_exists(flag_vact));
        CHECK(!file_exists(flag_icpt));

        /* Verify 4/4 concatenated ADTS AAC frames split & decoded by FAAD2 with 0 errors */
        iccoa_session_get_stats(sess, &st);
        CHECK(st.mpegts.pmt_locked == 1 && st.mpegts.video_pid == 0x0200u && st.mpegts.audio_pid == 0x0201u);
        CHECK(st.mpegts.audio_adts_frames == 4u);
        iccoa_audio_stats_t aust;
        iccoa_audio_get_stats(audio, &aust);
        CHECK(aust.aac_frames_decoded >= 3u && aust.aac_decode_errors == 0u && aust.music_frames_in >= 2048u);

        /* Now push MEDIA(57229) 16kHz mono TTS PCM -> verify dual-bus mixing + 0.25x music ducking! */
        iccoa_pb_notify_audio_player_state_t ttst;
        memset(&ttst, 0, sizeof(ttst));
        ttst.type            = ICCOA_AUDIO_TTS;
        ttst.state           = ICCOA_AUDIO_STATE_START;
        ttst.sample_rate     = 16000;
        ttst.channel_mask    = ICCOA_CH_MONO;
        ttst.encoding_format = ICCOA_ENC_PCM_16BIT;
        ttst.has_mime_type   = true;
        snprintf(ttst.mime_type, sizeof(ttst.mime_type), "audio/raw");
        CHECK(iccoa_pb_encode_notify_audio_player_state(&ttst, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 207u, pb_buf, pb_len) == ICCOA_OK);

        uint8_t tts_pcm_le[640]; /* 320 mono samples @ 16kHz = 20ms -> 960 stereo frames @ 48kHz */
        for (int i = 0; i < 320; i++) {
            iccoa_wr_le16(tts_pcm_le + (size_t)i * 2u, (uint16_t)(int16_t)6000);
        }
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_media,
                                  ICCOA_CAT_AUDIO, ICCOA_AUDIO_TTS,
                                  ICCOA_FMT_RAW, ICCOA_MSG_SEND, 208u,
                                  tts_pcm_le, sizeof(tts_pcm_le)) == ICCOA_OK);
        drain_car_poll(sess);

        int16_t mixed[960 * 2];
        size_t pulled = iccoa_audio_mixer_pull(audio, mixed, 960u);
        CHECK(pulled == 960u);
        iccoa_audio_get_stats(audio, &aust);
        CHECK(aust.overlay_frames_in >= 900u && aust.ducked_frames >= 900u);

        /* Step 9: Dual-Finger Pinch UIBC JSON (ch_uibc=5) + CustomKeyEvent (ch_ctrl=2) + DayNight & SENSOR (ch_sensor=8) */
        iccoa_udp_pkt_t tp;
        memset(&tp, 0, sizeof(tp));
        tp.magic = ICCOA_VEHICLE_UDP_MAGIC;
        tp.type  = ICCOA_UDP_TYPE_RAW2;
        tp.g1    = 2;
        tp.rel_x = 836; tp.rel_y = 374; tp.p1 = 40; tp.p2 = 0;
        iccoa_session_on_touch(sess, &tp);
        tp.p1 = 60;
        iccoa_session_on_touch(sess, &tp);
        tp.type = ICCOA_UDP_TYPE_RELEASE;
        iccoa_session_on_touch(sess, &tp);

        /* Expect compact '}' delimited UIBC JSON sequence on ch_uibc (5) with 261/262 pointer actions */
        int uibc_dual_count = 0, uibc_total = 0;
        bool got_ptr_down_261 = false, got_ptr_up_262 = false, got_bad_5_6 = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
            if (rch == ch_uibc) {
                rbuf[rlen] = '\0';
                uibc_total++;
                CHECK(rbuf[rlen - 1u] == '}');
                if (strstr((char *)rbuf, "\"count\":2") != NULL &&
                    strstr((char *)rbuf, "\"trackID1\":1") != NULL) {
                    uibc_dual_count++;
                }
                if (strstr((char *)rbuf, "\"action\":261,") != NULL) got_ptr_down_261 = true;
                if (strstr((char *)rbuf, "\"action\":262,") != NULL) got_ptr_up_262 = true;
                if (strstr((char *)rbuf, "\"action\":5,") != NULL ||
                    strstr((char *)rbuf, "\"action\":6,") != NULL) {
                    got_bad_5_6 = true;
                }
            }
        }
        CHECK(uibc_total >= 4 && uibc_dual_count >= 3);
        CHECK(got_ptr_down_261 && got_ptr_up_262 && !got_bad_5_6);

        /* Steering wheel Voice short press (0x1FAB = 8107) -> CustomKeyEvent(12) on ch_ctrl (2) */
        iccoa_session_on_key_event(sess, ICCOA_KEY_ACTION_CLICK, ICCOA_KEY_VR_START,
                                   ICCOA_KEY_SRC_KEYPANEL, 180, 0);
        int vr_keys_rx = 0;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_CUSTOM_KEY_EVENT) {
                iccoa_pb_custom_key_event_t kev;
                if (iccoa_pb_decode_custom_key_event(dec + 20u, dec_len - 20u, &kev) == ICCOA_OK &&
                    kev.keycode == ICCOA_KEY_VR_START) {
                    vr_keys_rx++;
                }
            }
        }
        CHECK(vr_keys_rx == 2); /* DOWN + UP */

        /* Vehicle status update (Night + Drive 65 km/h) -> DayNight(15) + SENSOR GearInfo(6)/Lights(2)/Light(7) */
        iccoa_vehicle_status_t vst;
        memset(&vst, 0, sizeof(vst));
        vst.valid           = 1;
        vst.effective_night = 1;
        vst.speed_kmh       = 65.0;
        vst.iccoa_gear      = ICCOA_VEH_GEAR_DRIVE;
        iccoa_session_on_vehicle_status(sess, &vst);
        CHECK(iccoa_session_send_sensor_update(sess, &vst) == ICCOA_OK);

        bool got_night = false, got_gear = false, got_lights = false, got_lux = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) != ICCOA_OK) {
                continue;
            }
            if (iccoa_ucar_unpack_header(dec, &rhdr) != ICCOA_OK) continue;
            if (rch == ch_ctrl && rhdr.method == ICCOA_CTRL_NOTIFY_SWITCH_DAY_OR_NIGHT) {
                iccoa_pb_switch_day_night_t dn;
                CHECK(iccoa_pb_decode_switch_day_night(dec + 20u, dec_len - 20u, &dn) == ICCOA_OK);
                CHECK(dn.mode == ICCOA_DAY_NIGHT_NIGHT);
                got_night = true;
            } else if (rch == ch_sensor && rhdr.method == ICCOA_SENSOR_GEAR_INFO) {
                iccoa_pb_sensor_gear_info_t gi;
                CHECK(iccoa_pb_decode_sensor_gear_info(dec + 20u, dec_len - 20u, &gi) == ICCOA_OK);
                CHECK(gi.gear == ICCOA_GEAR_DRIVE && gi.speed == 65u);
                got_gear = true;
            } else if (rch == ch_sensor && rhdr.method == ICCOA_SENSOR_LIGHTS) {
                iccoa_pb_sensor_lights_t lt;
                CHECK(iccoa_pb_decode_sensor_lights(dec + 20u, dec_len - 20u, &lt) == ICCOA_OK);
                CHECK(lt.low_beam_on == true);
                got_lights = true;
            } else if (rch == ch_sensor && rhdr.method == ICCOA_SENSOR_LIGHT_SENSOR_INFO) {
                got_lux = true;
            }
        }
        CHECK(got_night && got_gear && got_lights && got_lux);

        /* Step 9b (P0-5 regression): NATIVE59 transient occlusion (Reverse gear / VIEW_RECT occluded)
         * MUST NOT set nvdec hidden=1 (prevents permanent black screen after R-cam / OEM popup)! */
        vst.reverse_gear = 1;
        vst.iccoa_gear   = ICCOA_VEH_GEAR_REVERSE;
        iccoa_session_on_vehicle_status(sess, &vst);
        CHECK(iccoa_nvdec_is_hidden(nvdec) == 0);
        bool got_bg = false, got_fg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
                got_bg = true;
            }
        }
        CHECK(got_bg);

        vst.reverse_gear = 0;
        vst.iccoa_gear   = ICCOA_VEH_GEAR_DRIVE;
        iccoa_session_on_vehicle_status(sess, &vst);
        CHECK(iccoa_nvdec_is_hidden(nvdec) == 0);
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) {
                got_fg = true;
            }
        }
        CHECK(got_fg);

        /* v1.3 P0-1 regression: Cold-start 4s grace period MUST ignore early VIEW_RECT(0) before
         * first visible rect arrives (prevents S26U pauseDisplay() black screen during [16,59] switch)! */
        iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
        CHECK(iccoa_nvdec_is_hidden(nvdec) == 0);
        got_bg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
                got_bg = true;
            }
        }
        CHECK(!got_bg);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.foreground == true && st.view_occluded == false);

        /* First visible VIEW_RECT(1) ends cold-start grace -> subsequent VIEW_RECT(0) enters v1.5 800ms debounce,
         * staying foreground for <800ms and emitting Background once persistent >=800ms! */
        iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
        iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
        CHECK(iccoa_nvdec_is_hidden(nvdec) == 0);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.foreground == true && st.view_occluded == false && st.view_hide_pending == true);
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 850u) == ICCOA_OK);
        got_bg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
                got_bg = true;
            }
        }
        CHECK(got_bg);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.foreground == false && st.view_occluded == true && st.view_hide_pending == false);

        /* 1Hz on_vehicle_status while view_occluded MUST NOT clobber view_occluded or emit Foreground! */
        vst.reverse_gear    = 0;
        vst.oem_override    = 0;
        vst.active_ent_conn = 160;
        iccoa_session_on_vehicle_status(sess, &vst);
        got_fg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) {
                got_fg = true;
            }
        }
        CHECK(!got_fg);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.foreground == false && st.view_occluded == true);

        iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
        CHECK(iccoa_nvdec_is_hidden(nvdec) == 0);
        got_fg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) {
                got_fg = true;
            }
        }
        CHECK(got_fg);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.foreground == true && st.view_occluded == false);

        /* Step 9c (P1-3 regression): Real CarPlay yield keeps native59_enable (passive observer)
         * and drops touch/video flags; when CarPlay exits, session MUST auto-recover! */
        iccoa_vehicle_set_carplay_active(vehicle, true);
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1400u) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.carplay_yielded == true && st.video_active == false);
        CHECK(file_exists(flag_n59));    /* MUST keep native59_enable during CarPlay yield! */
        CHECK(!file_exists(flag_vact));
        CHECK(!file_exists(flag_icpt));
        CHECK(!file_exists(flag_reqhb));
        CHECK(!file_exists(flag_quiet));
        got_bg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
                got_bg = true;
            }
        }
        CHECK(got_bg);

        iccoa_vehicle_set_carplay_active(vehicle, false);
        CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1500u) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.carplay_yielded == false && st.video_active == true);
        CHECK(file_exists(flag_n59));
        CHECK(file_exists(flag_vact));
        CHECK(file_exists(flag_icpt));
        CHECK(file_exists(flag_reqhb));
        CHECK(file_exists(flag_quiet));
        got_fg = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) {
                got_fg = true;
            }
        }
        CHECK(got_fg);

        /* Step 10: Clean Disconnect(23) with SEND_SYNC(3) & empty 0-byte body! */
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_DISCONNECT,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 299u, NULL, 0u) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 299u));
        CHECK(!iccoa_session_is_alive(sess));
        iccoa_session_get_stats(sess, &st);
        CHECK(st.clean_disconnect == true);
        CHECK(pipe.car_to_phone.truncation_errors == 0u);

        iccoa_session_disconnect(sess);
        CHECK(!file_exists(flag_n59));
        CHECK(!file_exists(flag_vact));
        CHECK(!file_exists(flag_icpt));
        CHECK(!file_exists(flag_reqhb));
        CHECK(!file_exists(flag_quiet));

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_vehicle_destroy(vehicle);
        iccoa_audio_destroy(audio);
        iccoa_nvdec_destroy(nvdec);
        iccoa_crypto_free(&car_crypto);
    }

    /* ======================================================================
     * PHASE 2: Persistence Reload -> Quick Reconnect + NotifyMirrorState(7)
     *          + 12s Idle Watchdog Self-Healing Verification
     * ====================================================================== */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", persist_dir);

        /* Fresh crypto context reloaded solely from disk persistence */
        iccoa_crypto_ctx_t car_crypto;
        CHECK(iccoa_crypto_init(&car_crypto, persist_dir) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);
        CHECK(memcmp(car_crypto.car_auth_key.pub, saved_car_pub, ICCOA_P256_PUB_RAW_LEN) == 0);
        CHECK(car_crypto.peer_count == 1u);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                  = &cfg;
        sopts.crypto               = &car_crypto;
        sopts.disable_bridge_flags = true;
        sopts.usb_idle_timeout_ms  = 12000u;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);

        /* Use ANOTHER set of dynamic channels (e.g. AUTH=22, CONTROL=25) */
        phone_send_ch1_create(&pipe, ICCOA_PORT_AUTH,    22, ICCOA_MUX_SOCK_TYPE_ACK, ICCOA_MUX_MSG_TYPE_UCAR);
        phone_send_ch1_create(&pipe, ICCOA_PORT_CONTROL, 25, ICCOA_MUX_SOCK_TYPE_ACK, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);

        /* Quick reconnect AuthRequest: NO auth_pk, NO auth_pk_hmac! */
        iccoa_p256_keypair_t phone_eph;
        uint8_t phone_nonce[32];
        CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_eph) == ICCOA_OK);
        CHECK(iccoa_crypto_random(&phone_crypto, phone_nonce, sizeof(phone_nonce)) == ICCOA_OK);

        iccoa_pb_auth_request_t qreq;
        memset(&qreq, 0, sizeof(qreq));
        qreq.version        = ICCOA_PROTO_VER_1_7;
        qreq.has_work_modes = true;
        qreq.work_modes     = 781;
        memcpy(qreq.agreement_pk, phone_eph.pub, 64);
        qreq.agreement_pk_len = 64;
        uint8_t psign[96];
        memcpy(psign, phone_eph.pub, 64);
        memcpy(psign + 64, phone_nonce, 32);
        CHECK(iccoa_crypto_ecdsa_sign(&phone_crypto, &phone_auth_kp, psign, 96,
                                      qreq.agreement_pk_sig, sizeof(qreq.agreement_pk_sig),
                                      &qreq.agreement_pk_sig_len) == ICCOA_OK);
        memcpy(qreq.random, phone_nonce, 32);
        qreq.random_len = 32;
        memcpy(qreq.id, phone_id, phone_id_len);
        qreq.id_len = phone_id_len;
        snprintf(qreq.model, sizeof(qreq.model), "SM-S9480");

        uint8_t pb_buf[1024], pkt_buf[1100];
        size_t pb_len = 0, pkt_len = 0;
        CHECK(iccoa_pb_encode_auth_request(&qreq, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        iccoa_ucar_header_t ahdr;
        memset(&ahdr, 0, sizeof(ahdr));
        ahdr.seq = 301u; ahdr.timestamp = 1765000100u; ahdr.source = ICCOA_SRC_PHONE;
        ahdr.data_format = ICCOA_FMT_PB3; ahdr.msg_type = ICCOA_MSG_REQ;
        ahdr.category = ICCOA_CAT_AUTH; ahdr.method = ICCOA_AUTH_METHOD_REQUEST;
        CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
        phone_send_mux_frame(&pipe, 22u, pkt_buf, pkt_len);
        drain_car_poll(sess);

        uint32_t rch = 0;
        uint8_t rbuf[1024];
        size_t rlen = 0;
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
        CHECK(rch == 22u);
        iccoa_pb_auth_response_t qres;
        CHECK(iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &qres) == ICCOA_OK);
        CHECK(qres.result == ICCOA_AUTH_RES_OK && qres.auth_pk_len == 0u);

        uint8_t shared[32], qkey[16];
        CHECK(iccoa_crypto_ecdh_shared(&phone_crypto, &phone_eph, qres.agreement_pk, shared) == ICCOA_OK);
        CHECK(iccoa_crypto_derive_session_key(shared, phone_nonce, qres.random, qkey) == ICCOA_OK);

        const char *cinfo = "quick-reconnect-ok";
        uint8_t gcm_out[256];
        size_t gcm_len = 0;
        CHECK(iccoa_gcm_encrypt_payload(&phone_crypto, qkey,
                                        (const uint8_t *)cinfo, strlen(cinfo),
                                        gcm_out, sizeof(gcm_out), &gcm_len) == ICCOA_OK);
        iccoa_pb_auth_confirm_t acfm = { gcm_out, gcm_len };
        CHECK(iccoa_pb_encode_auth_confirm(&acfm, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        ahdr.seq = 302u; ahdr.msg_type = ICCOA_MSG_SEND; ahdr.method = ICCOA_AUTH_METHOD_CONFIRM;
        CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
        phone_send_mux_frame(&pipe, 22u, pkt_buf, pkt_len);
        drain_car_poll(sess);

        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.auth_confirmed && st.was_quick_reconnect);

        /* Also test post-CONTROL immediate activation compatibility (non-Samsung OEM phone
         * sending 7236/4321 SERVER(1) AFTER AUTH + CONTROL(57219) are already established) */
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        phone_send_ch1_create(&pipe, ICCOA_PORT_UIBC, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(sess);
        bool got_rtsp_cli = false, got_uibc_cli = false, got_rtp_srv = false;
        for (;;) {
            uint32_t c1 = 0;
            uint8_t cbuf[64];
            size_t clen = 0;
            if (!phone_recv_mux_frame(&pipe, &c1, cbuf, sizeof(cbuf), &clen)) break;
            CHECK(c1 == ICCOA_MUX_CH_CONTROL_MUX && clen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(cbuf, &m) == ICCOA_OK);
            CHECK(m.port != ICCOA_PORT_AUTH); /* MUST NOT re-request AUTH after AUTH is already confirmed! */
            if (m.port == ICCOA_PORT_RTSP && m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT && m.channel_id == 3) {
                got_rtsp_cli = true;
            } else if (m.port == ICCOA_PORT_UIBC && m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT && m.channel_id == 5) {
                got_uibc_cli = true;
            } else if (m.port == ICCOA_PORT_RTP && m.socket_type == ICCOA_MUX_SOCK_TYPE_SERVER && m.channel_id == -1) {
                got_rtp_srv = true;
            } else {
                CHECK(false);
            }
        }
        CHECK(got_rtsp_cli && got_uibc_cli && got_rtp_srv);

        /* Verify clean close via NotifyMirrorState(7, DISCONNECT_LINK=1) */
        iccoa_pb_notify_mirror_state_t ms = { ICCOA_MIRROR_DISCONNECT_LINK };
        CHECK(iccoa_pb_encode_notify_mirror_state(&ms, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, qkey, 25u,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MIRROR_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 303u, pb_buf, pb_len) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(!iccoa_session_is_alive(sess));
        iccoa_session_get_stats(sess, &st);
        CHECK(st.clean_disconnect == true);

        iccoa_session_destroy(sess);

        /* Verify 30s pre-AUTH watchdog tolerance (OriginOS 6 consent popup) AND 12s post-AUTH watchdog! */
        pipe.connected   = true;
        pipe.reset_calls = 0;
        iccoa_session_t *wd_sess = iccoa_session_create(tr, &sopts);
        CHECK(wd_sess != NULL);
        uint64_t t0 = iccoa_mux_get_last_rx_ms(iccoa_session_get_mux(wd_sess));
        CHECK(iccoa_session_tick(wd_sess, t0 + 12500u) == ICCOA_OK);
        CHECK(pipe.reset_calls == 0);
        CHECK(iccoa_session_tick(wd_sess, t0 + 29000u) == ICCOA_OK);
        CHECK(pipe.reset_calls == 0);
        CHECK(iccoa_session_tick(wd_sess, t0 + 30500u) == ICCOA_ERR_TIMEOUT);
        CHECK(pipe.reset_calls == 1);
        CHECK(!iccoa_session_is_alive(wd_sess));
        iccoa_session_destroy(wd_sess);

        /* Post-AUTH watchdog tightens back to 12s */
        pipe.connected   = true;
        pipe.reset_calls = 0;
        iccoa_session_t *wd_post = iccoa_session_create(tr, &sopts);
        CHECK(wd_post != NULL);
        iccoa_mux_set_auth_confirmed(iccoa_session_get_mux(wd_post), true);
        t0 = iccoa_mux_get_last_rx_ms(iccoa_session_get_mux(wd_post));
        CHECK(iccoa_session_tick(wd_post, t0 + 11000u) == ICCOA_OK);
        CHECK(pipe.reset_calls == 0);
        CHECK(iccoa_session_tick(wd_post, t0 + 12500u) == ICCOA_ERR_TIMEOUT);
        CHECK(pipe.reset_calls == 1);
        CHECK(!iccoa_session_is_alive(wd_post));
        iccoa_session_destroy(wd_post);

        /* P1-2 regression: Truncated mid-frame (half header & half payload) MUST exit on watchdog
         * timeout + trigger reset_device() instead of looping forever in mux_read_exact()! */
        sopts.usb_idle_timeout_ms = 40u;

        pipe.connected = true;
        pipe.reset_calls = 0;
        pipe.phone_to_car.head = pipe.phone_to_car.tail = pipe.phone_to_car.used = 0;
        iccoa_session_t *half_hdr_sess = iccoa_session_create(tr, &sopts);
        CHECK(half_hdr_sess != NULL);
        const uint8_t partial_hdr[4] = { 0x00u, 0x00u, 0x00u, 0x19u };
        CHECK(mq_push(&pipe.phone_to_car, partial_hdr, sizeof(partial_hdr)) == ICCOA_OK);
        CHECK(iccoa_session_poll_once(half_hdr_sess, 200u) == ICCOA_ERR_TIMEOUT);
        CHECK(pipe.reset_calls == 1);
        CHECK(!iccoa_session_is_alive(half_hdr_sess));
        iccoa_session_destroy(half_hdr_sess);

        pipe.connected = true;
        pipe.reset_calls = 0;
        pipe.phone_to_car.head = pipe.phone_to_car.tail = pipe.phone_to_car.used = 0;
        iccoa_session_t *half_body_sess = iccoa_session_create(tr, &sopts);
        CHECK(half_body_sess != NULL);
        uint8_t trunc_frame[14];
        iccoa_wr_be32(trunc_frame + 0u, 25u); /* channel */
        iccoa_wr_be32(trunc_frame + 4u, 32u); /* declared payload length = 32B */
        memset(trunc_frame + 8u, 0xAB, 6u);   /* only 6B actually delivered */
        CHECK(mq_push(&pipe.phone_to_car, trunc_frame, sizeof(trunc_frame)) == ICCOA_OK);
        CHECK(iccoa_session_poll_once(half_body_sess, 200u) == ICCOA_ERR_TIMEOUT);
        CHECK(pipe.reset_calls == 1);
        CHECK(!iccoa_session_is_alive(half_body_sess));
        iccoa_session_destroy(half_body_sess);

        pipe_free(&pipe);
        iccoa_crypto_free(&car_crypto);
    }

    iccoa_crypto_free(&phone_crypto);
}

/* ============================================================================
 * 7. Suite 3: v1.1 AOA SEND_STRING NUL Wire Encoding & Strict URB Validation
 * ============================================================================ */

static void test_suite_v11_aoa_wire_and_urb_validation(void) {
    CHECK(strcmp(ICCOA_DAEMON_VERSION, "2.0.17") == 0);
    CHECK(strcmp(ICCOA_VERSION, "2.0.17") == 0);
    CHECK(strcmp(ICCOA_VERSION_STR, "2.0.17") == 0);
    CHECK(strcmp(iccoa_err_str(ICCOA_ERR_USB_UNPLUGGED), "USB_UNPLUGGED") == 0);
    CHECK(strcmp(ICCOA_SDK_VERSION, "v1.5.1-touareg-qnx") == 0);
    CHECK(ICCOA_MPEGTS_IDLE_FLUSH_MS == 150u);
    CHECK(ICCOA_VIEW_HIDE_DEBOUNCE_MS == 800u);
    CHECK(ICCOA_RTSP_IDR_MIN_INTERVAL_MS == 1000u);
    CHECK(ICCOA_USB_RX_RING_CAP == (2u * 1024u * 1024u));
    CHECK(ICCOA_USB_RX_BACKPRESSURE_MIN_FREE == (64u * 1024u));
    CHECK(ICCOA_AOA_2D00_DEBOUNCE_MS == 250u);
    CHECK(ICCOA_AUDIO_RELEASE_COOLDOWN_MS == 400u);
    CHECK(ICCOA_AUDIO_TRANSIT_RETRY_MS == 300u);
    CHECK(ICCOA_AUDIO_TRANSIT_MAX_RETRIES == 3u);
    CHECK(ICCOA_AUDIO_WD_L1_SILENCE_MS == 4500u);
    CHECK(ICCOA_AUDIO_WD_L1_PAUSE_GAP_MS == 250u);
    CHECK(ICCOA_AUDIO_WD_L2_OBSERVE_MS == 3500u);
    CHECK(ICCOA_AUDIO_WD_L2_COOLDOWN_MS == 60000u);
    CHECK(ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS == 2u);
    CHECK(ICCOA_MUX_ZOMBIE_NO_CH1_MS == 2500u);
    CHECK(strcmp(ICCOA_AUDIO_DEFAULT_DEV, "/dev/snd/MPL8") == 0);
    CHECK(ICCOA_AUDIO_DEFAULT_CONN == 167);
    CHECK(ICCOA_DEFAULT_FPS == 30u);
    CHECK(ICCOA_DEFAULT_RTSP_DELAY_MS == 800u);
    CHECK(ICCOA_USB_RX_URB_COUNT == 4u);
    CHECK(ICCOA_USB_RX_TIMEOUT_MS == ICCOA_USBD_TIME_INFINITY);
    CHECK(ICCOA_AOA_INITIAL_DELAY_MS == 400u);
    CHECK(ICCOA_AOA_AFTER_GET_PROTO_MS == 15u);
    CHECK(ICCOA_AOA_BETWEEN_STRINGS_MS == 10u);
    CHECK(ICCOA_AOA_BEFORE_START_MS == 20u);
    CHECK(ICCOA_AOA_HOLD_AFTER_START_MS == 300u);
    CHECK(ICCOA_AOA_RETRY_INTERVAL_MS == 5000u);
    CHECK(ICCOA_AOA_MAX_ATTEMPTS == 12u);

    /* Verify ALL 6 bRequest=52 strings carry mandatory trailing '\0' (wire_len == strlen + 1, OEM gal @ 0x11b56c) */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    char serial[256];
    CHECK(iccoa_config_format_aoa_serial(&cfg, serial, sizeof(serial)) > 20);

    const char *strings[6] = {
        ICCOA_AOA_MANUFACTURER,
        ICCOA_AOA_MODEL,
        ICCOA_AOA_DESCRIPTION,
        ICCOA_AOA_VERSION,
        ICCOA_AOA_URI,
        serial
    };
    for (int i = 0; i < 6; i++) {
        uint8_t dma[512];
        memset(dma, 0xAA, sizeof(dma));
        uint32_t wire_len = 0;
        size_t slen = strlen(strings[i]);
        CHECK(iccoa_aoa_encode_string_wire(strings[i], dma, sizeof(dma), &wire_len) == ICCOA_OK);
        CHECK(wire_len == (uint32_t)(slen + 1u));
        CHECK(memcmp(dma, strings[i], slen) == 0);
        CHECK(dma[slen] == '\0');
        CHECK(dma[slen + 1u] == 0xAAu); /* no overwrite past wire_len */
    }

    /* Empty string -> 1 byte NUL; over-255 string -> truncated to 255 + 1 NUL = 256 bytes */
    uint8_t small[8];
    uint32_t wlen = 0;
    memset(small, 0x55, sizeof(small));
    CHECK(iccoa_aoa_encode_string_wire("", small, sizeof(small), &wlen) == ICCOA_OK);
    CHECK(wlen == 1u && small[0] == '\0');

    char long_str[300];
    memset(long_str, 'X', 299);
    long_str[299] = '\0';
    uint8_t dma256[256];
    CHECK(iccoa_aoa_encode_string_wire(long_str, dma256, 255u, &wlen) == ICCOA_ERR_OVERFLOW);
    CHECK(iccoa_aoa_encode_string_wire(long_str, dma256, sizeof(dma256), &wlen) == ICCOA_OK);
    CHECK(wlen == 256u && dma256[254] == 'X' && dma256[255] == '\0');

    /* Strict URB completion check: reject INPROG(0), STALL(0x04), non-zero rc/st_rc, and OUT short xfer */
    CHECK(iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_CMP, false, 2u, 2u));
    CHECK(iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_CMP, true, 6u, 6u));
    CHECK(iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_CMP, true, 0u, 0u)); /* AOA_START len=0 */
    CHECK(!iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_INPROG, true, 6u, 6u));
    CHECK(!iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_CMP | 0x04u, true, 6u, 6u)); /* STALL */
    CHECK(!iccoa_aoa_urb_status_is_ok(0, -1, ICCOA_USBD_STATUS_CMP, true, 6u, 6u));        /* st_rc != 0 */
    CHECK(!iccoa_aoa_urb_status_is_ok(5, 0, ICCOA_USBD_STATUS_CMP, true, 6u, 6u));         /* io_rc != 0 */
    CHECK(!iccoa_aoa_urb_status_is_ok(0, 0, ICCOA_USBD_STATUS_CMP, true, 6u, 5u));         /* OUT short xfer */
}

/* ============================================================================
 * 8. Suite 4: v1.1 400ms Async Probe Delay + 5s x 5 Retry + Cancel Scheduler
 * ============================================================================ */

static void test_suite_v11_aoa_probe_scheduler(void) {
    iccoa_aoa_probe_sched_t sched;
    iccoa_aoa_probe_schedule_init(&sched,
                                  ICCOA_AOA_INITIAL_DELAY_MS,
                                  ICCOA_AOA_RETRY_INTERVAL_MS,
                                  ICCOA_AOA_MAX_ATTEMPTS);

    iccoa_aoa_probe_dev_id_t s26u_if0;
    memset(&s26u_if0, 0, sizeof(s26u_if0));
    s26u_if0.path = 0; s26u_if0.devno = 4; s26u_if0.generation = 1;
    s26u_if0.vendor = 0x04E8u; s26u_if0.device = 0x6860u; s26u_if0.config = 1; s26u_if0.iface = 0;

    iccoa_aoa_probe_dev_id_t s26u_if1 = s26u_if0;
    s26u_if1.iface = 1;
    iccoa_aoa_probe_dev_id_t s26u_if2 = s26u_if0;
    s26u_if2.iface = 2;

    /* Scenario A: Multi-interface dedup + 400ms initial delay + 5s x 5 retries */
    bool is_new = false;
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &s26u_if0, 1000u, &is_new) == ICCOA_OK);
    CHECK(is_new == true);
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &s26u_if1, 1002u, &is_new) == ICCOA_OK);
    CHECK(is_new == false);
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &s26u_if2, 1004u, &is_new) == ICCOA_OK);
    CHECK(is_new == false);
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 1u);

    uint32_t wait_ms = 0;
    CHECK(iccoa_aoa_probe_schedule_next_wait_ms(&sched, 1004u, &wait_ms));
    CHECK(wait_ms == 396u); /* sibling insertions MUST NOT reset the 400ms deadline */

    iccoa_aoa_probe_slot_t job;
    size_t idx = 99;
    /* Must NOT fire at t=+4ms (mediaconnector race window) or t=+399ms */
    CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, 1004u, &job, &idx));
    CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, 1399u, &job, &idx));
    /* Fires at t=+400ms with all 3 fallback interfaces tracked */
    CHECK(iccoa_aoa_probe_schedule_pop_due(&sched, 1400u, &job, &idx));
    CHECK(job.attempts == 1u && job.iface_count == 3u && job.vid == 0x04E8u && job.pid == 0x6860u);
    CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, 1400u, &job, &idx)); /* already in_progress */

    /* Complete attempts 1..ICCOA_AOA_MAX_ATTEMPTS (12), each spaced 5000ms apart */
    uint64_t t = 1800u; /* attempt 1 completed after ~100ms ctrl + 300ms hold */
    iccoa_aoa_probe_schedule_complete(&sched, 0, 4, 1, t, ICCOA_AOA_PROBE_RES_SENT);
    for (uint32_t att = 2u; att <= ICCOA_AOA_MAX_ATTEMPTS; att++) {
        CHECK(iccoa_aoa_probe_schedule_next_wait_ms(&sched, t, &wait_ms));
        CHECK(wait_ms == 5000u);
        CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, t + 4999u, &job, &idx));
        CHECK(iccoa_aoa_probe_schedule_pop_due(&sched, t + 5000u, &job, &idx));
        CHECK(job.attempts == att);
        t += 5400u;
        iccoa_aoa_probe_result_t r = (att == 3u) ? ICCOA_AOA_PROBE_RES_RETRYABLE_ERR
                                                 : ICCOA_AOA_PROBE_RES_SENT;
        iccoa_aoa_probe_schedule_complete(&sched, 0, 4, 1, t, r);
    }
    /* After final attempt completes, slot MUST deactivate */
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 0u);
    CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, t + 100000u, &job, &idx));

    /* Scenario B: 18D1:2D0x AOA attach cancels pending retry immediately */
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &s26u_if0, 100000u, &is_new) == ICCOA_OK && is_new);
    CHECK(iccoa_aoa_probe_schedule_pop_due(&sched, 100400u, &job, &idx));
    iccoa_aoa_probe_schedule_complete(&sched, 0, 4, 1, 100800u, ICCOA_AOA_PROBE_RES_SENT);
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 1u);
    CHECK(iccoa_aoa_probe_schedule_cancel_all(&sched) == 1u);
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 0u);
    CHECK(!iccoa_aoa_probe_schedule_is_active(&sched, 0, 4, 1));
    CHECK(!iccoa_aoa_probe_schedule_pop_due(&sched, 110000u, &job, &idx));

    /* Scenario C: Unplug cancels matching device (even mid-probe) without hurting other slots,
     * and PERMANENT_SKIP (e.g. pure UMASS SSD) drops immediately with zero retries */
    iccoa_aoa_probe_dev_id_t dev5 = s26u_if0;
    dev5.devno = 5; dev5.device = 0x4001u;
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &s26u_if0, 70000u, &is_new) == ICCOA_OK && is_new);
    CHECK(iccoa_aoa_probe_schedule_enqueue(&sched, &dev5,     70010u, &is_new) == ICCOA_OK && is_new);
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 2u);
    CHECK(iccoa_aoa_probe_schedule_pop_due(&sched, 70400u, &job, &idx));
    CHECK(job.devno == 4u);
    /* Unplug devno 4 while in_progress */
    CHECK(iccoa_aoa_probe_schedule_cancel_device(&sched, 0, 4, 1) == true);
    CHECK(!iccoa_aoa_probe_schedule_is_active(&sched, 0, 4, 1));
    CHECK(iccoa_aoa_probe_schedule_is_active(&sched, 0, 5, 1));
    /* Late complete() for cancelled devno 4 MUST NOT resurrect the slot */
    iccoa_aoa_probe_schedule_complete(&sched, 0, 4, 1, 70450u, ICCOA_AOA_PROBE_RES_SENT);
    CHECK(!iccoa_aoa_probe_schedule_is_active(&sched, 0, 4, 1));
    /* Pop devno 5 and mark PERMANENT_SKIP -> immediately dropped */
    CHECK(iccoa_aoa_probe_schedule_pop_due(&sched, 70410u, &job, &idx));
    CHECK(job.devno == 5u);
    iccoa_aoa_probe_schedule_complete(&sched, 0, 5, 1, 70420u, ICCOA_AOA_PROBE_RES_PERMANENT_SKIP);
    CHECK(iccoa_aoa_probe_schedule_pending_count(&sched) == 0u);
}

/* ============================================================================
 * 9. Suite 5: v1.1 60s Persist Directory Readiness Retry Logic
 * ============================================================================ */

typedef struct mock_persist_ctx {
    int  calls;
    int  ready_on_call;
    int  stop_on_check;
    int  stop_checks;
} mock_persist_ctx_t;

static bool mock_persist_probe(const char *dir, void *user) {
    (void)dir;
    mock_persist_ctx_t *c = (mock_persist_ctx_t *)user;
    c->calls++;
    return (c->ready_on_call > 0 && c->calls >= c->ready_on_call);
}

static bool mock_persist_stop(void *user) {
    mock_persist_ctx_t *c = (mock_persist_ctx_t *)user;
    c->stop_checks++;
    return (c->stop_on_check > 0 && c->stop_checks >= c->stop_on_check);
}

static void test_suite_v11_persist_dir_retry(void) {
    CHECK(ICCOA_PERSIST_WAIT_MAX_MS == 60000u);
    CHECK(ICCOA_PERSIST_WAIT_STEP_MS == 500u);

    /* Case A: Succeeds on 3rd attempt (simulating early boot /mnt/persist_new mount delay) */
    mock_persist_ctx_t ctxA = { 0, 3, 0, 0 };
    uint32_t attempts = 0;
    int rc = iccoa_persist_dir_wait_ready("/mnt/persist_new/vw_iccoa", 2000u, 10u,
                                          mock_persist_stop, mock_persist_probe, &ctxA, &attempts);
    CHECK(rc == ICCOA_OK && attempts == 3u && ctxA.calls == 3);

    /* Case B: Immediate exit on SIGTERM / /tmp/iccoa_stop during retry */
    mock_persist_ctx_t ctxB = { 0, 0, 2, 0 };
    attempts = 0;
    rc = iccoa_persist_dir_wait_ready("/mnt/persist_new/vw_iccoa", 60000u, 50u,
                                      mock_persist_stop, mock_persist_probe, &ctxB, &attempts);
    CHECK(rc == ICCOA_ERR_AGAIN && attempts == 1u);

    /* Case C: Clean timeout when persist_dir never becomes writable */
    mock_persist_ctx_t ctxC = { 0, 0, 0, 0 };
    attempts = 0;
    rc = iccoa_persist_dir_wait_ready("/mnt/persist_new/vw_iccoa", 35u, 10u,
                                      NULL, mock_persist_probe, &ctxC, &attempts);
    CHECK(rc == ICCOA_ERR_TIMEOUT && attempts >= 2u);

    /* Case D: Real filesystem readiness probe (creates leaf dir, verifies writable, cleans probe file) */
    const char *real_dir = "build/test_s26u_persist_v11";
    CHECK(iccoa_persist_dir_try_ready(real_dir) == true);
    CHECK(!file_exists("build/test_s26u_persist_v11/.iccoa_rw_probe"));
    /* Non-existent unmounted parent MUST return false (never silently succeed on missing mount!) */
    CHECK(iccoa_persist_dir_try_ready("build/no_such_mount_v11_xyz/vw_iccoa") == false);
}

/* ============================================================================
 * 10. Suite 6: v1.2 P0-1 Two-Write Bulk OUT Guard + P0-2 QNX URB Classifier
 *              + Passive Apple (0x05AC) USB Tracker
 * ============================================================================ */

static void test_suite_v12_mux_two_write_urb_classify_and_apple_tracker(void) {
    /* 6a. Negative test proving acc_pkt_queue_t catches coalesced 18B header+body writes! */
    mock_aoa_pipe_t bad_pipe;
    pipe_init(&bad_pipe);
    uint8_t coalesced18[18];
    iccoa_wr_be32(coalesced18 + 0, 1u);
    iccoa_wr_be32(coalesced18 + 4, 10u);
    memset(coalesced18 + 8, 0x55, 10u);
    CHECK(acc_pq_push_bulk(&bad_pipe.car_to_phone, coalesced18, sizeof(coalesced18)) == ICCOA_OK);
    uint32_t out_ch = 0;
    uint8_t out_buf[64];
    size_t out_len = 0;
    CHECK(!phone_recv_mux_frame(&bad_pipe, &out_ch, out_buf, sizeof(out_buf), &out_len));
    CHECK(bad_pipe.car_to_phone.truncation_errors == 1u);
    pipe_free(&bad_pipe);

    /* 6b. Verify iccoa_mux_send_channel ALWAYS issues 2 separate Bulk OUT writes for 0B, 3B, 10B, 5000B! */
    mock_aoa_pipe_t good_pipe;
    pipe_init(&good_pipe);
    iccoa_transport_t tr = { &g_mock_pipe_ops, &good_pipe };
    iccoa_mux_t *mux = iccoa_mux_create(tr, NULL, 12000u);
    CHECK(mux != NULL);

    uint64_t before = good_pipe.car_to_phone.pkts_pushed;
    CHECK(iccoa_mux_send_channel(mux, 5u, NULL, 0u) == ICCOA_OK);
    CHECK(good_pipe.car_to_phone.pkts_pushed - before == 2u); /* 8B hdr + 8B zero pad */
    CHECK(phone_recv_mux_frame(&good_pipe, &out_ch, out_buf, sizeof(out_buf), &out_len));
    CHECK(out_ch == 5u && out_len == 0u && good_pipe.car_to_phone.truncation_errors == 0u);

    const uint8_t three[3] = { 0x11, 0x22, 0x33 };
    before = good_pipe.car_to_phone.pkts_pushed;
    CHECK(iccoa_mux_send_channel(mux, 5u, three, 3u) == ICCOA_OK);
    CHECK(good_pipe.car_to_phone.pkts_pushed - before == 2u); /* 8B hdr + 8B padded body */
    CHECK(phone_recv_mux_frame(&good_pipe, &out_ch, out_buf, sizeof(out_buf), &out_len));
    CHECK(out_ch == 5u && out_len == 3u && memcmp(out_buf, three, 3u) == 0);
    CHECK(good_pipe.car_to_phone.truncation_errors == 0u);

    uint8_t ten[10] = { 0, 0, 0x1C, 0x44, 0xFF, 0xFF, 0xFF, 0xFF, 1, 2 };
    before = good_pipe.car_to_phone.pkts_pushed;
    CHECK(iccoa_mux_send_channel(mux, 1u, ten, 10u) == ICCOA_OK);
    CHECK(good_pipe.car_to_phone.pkts_pushed - before == 2u); /* 8B hdr + 10B body (NEVER coalesced!) */
    CHECK(phone_recv_mux_frame(&good_pipe, &out_ch, out_buf, sizeof(out_buf), &out_len));
    CHECK(out_ch == 1u && out_len == 10u && memcmp(out_buf, ten, 10u) == 0);
    CHECK(good_pipe.car_to_phone.truncation_errors == 0u);

    iccoa_mux_destroy(mux);
    pipe_free(&good_pipe);

    /* 6c. iccoa_qnx_urb_classify() full matrix (P0-2 io-usb dirty slab actual_len blocker) */
    iccoa_urb_class_t cls;

    /* Normal USBD_STATUS_CMP (0x01000000) with 10B payload -> accept_data = true */
    iccoa_qnx_urb_classify(0, 0x01000000u, 10u, 16384u, &cls);
    CHECK(cls.is_cmp && cls.accept_data && !cls.is_timeout && !cls.is_aborted &&
          !cls.is_noanswer && !cls.need_reset_pipe && !cls.fatal);

    /* Normal USBD_STATUS_CMP (0x01000000) ZLP (xlen=0) -> is_cmp=true, accept_data=false */
    iccoa_qnx_urb_classify(0, 0x01000000u, 0u, 16384u, &cls);
    CHECK(cls.is_cmp && !cls.accept_data && !cls.fatal);

    /* Normal CMP but xlen > buf_size -> rejected */
    iccoa_qnx_urb_classify(0, 0x01000000u, 16385u, 16384u, &cls);
    CHECK(cls.is_cmp && !cls.accept_data);

    /* Non-zero st_rc -> rejected even if st == 0x01000000 */
    iccoa_qnx_urb_classify(-1, 0x01000000u, 10u, 16384u, &cls);
    CHECK(!cls.is_cmp && !cls.accept_data);

    /* TIMEOUT | CMP_ERR (0x06000000) + dirty io-usb slab xlen=10 -> MUST DROP! */
    iccoa_qnx_urb_classify(0, 0x06000000u, 10u, 16384u, &cls);
    CHECK(!cls.is_cmp && cls.is_timeout && !cls.is_aborted && !cls.fatal && !cls.accept_data);

    /* ABORTED | CMP_ERR (0x0a000000) + dirty io-usb slab xlen=18 -> MUST DROP & FATAL! */
    iccoa_qnx_urb_classify(0, 0x0a000000u, 18u, 16384u, &cls);
    CHECK(!cls.is_cmp && !cls.is_timeout && cls.is_aborted && cls.fatal && !cls.accept_data);

    /* CMP_ERR | STALL (0x02000004) -> reset pipe, drop dirty xlen, non-fatal */
    iccoa_qnx_urb_classify(0, 0x02000004u, 8u, 16384u, &cls);
    CHECK(!cls.is_cmp && cls.need_reset_pipe && !cls.fatal && !cls.accept_data);

    /* CMP_ERR | DEV_NOANSWER (0x02000005) -> fatal, drop dirty xlen */
    iccoa_qnx_urb_classify(0, 0x02000005u, 8u, 16384u, &cls);
    CHECK(!cls.is_cmp && cls.is_noanswer && cls.fatal && !cls.accept_data);

    /* 6d. Passive zero-intrusion Apple (0x05AC) device tracker: dedup + vendor-agnostic removal */
    iccoa_apple_usb_tracker_t atr;
    iccoa_apple_usb_tracker_init(&atr);
    CHECK(!iccoa_apple_usb_tracker_has_any(&atr));

    bool changed = false;
    uint16_t rpid = 0;
    /* iPhone 15 Pro multi-interface insertion (same path=0, devno=6, gen=2) */
    CHECK(iccoa_apple_usb_tracker_on_insert(&atr, 0, 6, 2, 0x12A8u, &changed) == true);
    CHECK(changed == true && atr.count == 1u && iccoa_apple_usb_tracker_has_any(&atr));
    CHECK(iccoa_apple_usb_tracker_on_insert(&atr, 0, 6, 2, 0x12A8u, &changed) == false);
    CHECK(changed == false && atr.count == 1u); /* deduplicated! */

    /* Second Apple device inserted */
    CHECK(iccoa_apple_usb_tracker_on_insert(&atr, 0, 7, 1, 0x12ABu, &changed) == true);
    CHECK(changed == false && atr.count == 2u);

    /* Remove first device strictly by (path, devno, generation) */
    CHECK(iccoa_apple_usb_tracker_on_remove(&atr, 0, 6, 2, &rpid, &changed) == true);
    CHECK(rpid == 0x12A8u && changed == false && atr.count == 1u && iccoa_apple_usb_tracker_has_any(&atr));
    /* Sibling interface removal for already-removed device -> no-op */
    CHECK(iccoa_apple_usb_tracker_on_remove(&atr, 0, 6, 2, &rpid, &changed) == false);
    CHECK(changed == false && atr.count == 1u);

    /* Remove second device -> presence flips 1 -> 0 */
    CHECK(iccoa_apple_usb_tracker_on_remove(&atr, 0, 7, 1, &rpid, &changed) == true);
    CHECK(rpid == 0x12ABu && changed == true && atr.count == 0u && !iccoa_apple_usb_tracker_has_any(&atr));
}

/* ============================================================================
 * 11. Suite 7: v1.2 P0-3 CarPlay Arbitration Regression (No Sticky 162 Lock!)
 * ============================================================================ */

static void write_text_file(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    if (fp) {
        (void)fwrite(text, 1, strlen(text), fp);
        fclose(fp);
    }
}

static void test_suite_v12_carplay_arbitration(void) {
    const char *br_path  = "build/test_v12_bridge.state";
    const char *hud_path = "build/test_v12_hud.state";
    remove(br_path);
    remove(hud_path);

    /* 7a. Real-car 12_plus_status.json scenario: sticky activeEntConn=162 + carPlayYield=true
     * with NO real CarPlay session -> MUST yield carplay_active == 0! */
    const char *sticky_plus_json =
        "{\"version\":\"v2.8.1\",\"effectiveNight\":true,"
        "\"vehicle\":{\"gear\":\"P\",\"gearMode\":1,\"speedKmh\":0.0,\"reverseGear\":false,\"standstill\":true},"
        "\"oemOverride\":{\"active\":false},"
        "\"btMedia\":{\"active\":false,\"playing\":false,\"carPlayYield\":true},"
        "\"audioFocus\":{\"bound\":true,\"activeConn\":162,\"activeEntConn\":162,\"heldConn\":-1}}";
    iccoa_vehicle_status_t vst;
    CHECK(iccoa_vehicle_parse_status_json(sticky_plus_json, &vst) == 0);
    CHECK(vst.active_conn == 162 && vst.active_ent_conn == 162);
    CHECK(vst.carplay_active == 0);

    /* Plus v2.8.2 forward-compatible carPlaySessionActive=true -> carplay_active == 1 */
    const char *plus_v282_json =
        "{\"version\":\"v2.8.2\",\"effectiveNight\":false,"
        "\"vehicle\":{\"gear\":\"D\",\"gearMode\":4,\"speedKmh\":20.0,\"reverseGear\":false},"
        "\"audioFocus\":{\"activeConn\":162,\"activeEntConn\":162,\"carPlaySessionActive\":true}}";
    CHECK(iccoa_vehicle_parse_status_json(plus_v282_json, &vst) == 0);
    CHECK(vst.carplay_active == 1);

    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.hud_state_path    = hud_path;
    vcfg.bridge_state_path = br_path;
    iccoa_vehicle_t *veh = iccoa_vehicle_create(&vcfg);
    CHECK(veh != NULL);

    /* 7b. Large (>1200 B) bridge state file parsing (defeats old 1024B truncation bug!) */
    char big_pad[1300];
    size_t pos = 0;
    pos += (size_t)snprintf(big_pad + pos, sizeof(big_pad) - pos, "stage=running\nhooked=true\nnative59=idle\n");
    for (int i = 0; i < 45 && pos + 32u < sizeof(big_pad); i++) {
        pos += (size_t)snprintf(big_pad + pos, sizeof(big_pad) - pos, "diag_padding_line_%02d=abcdef012345\n", i);
    }
    CHECK(pos > 1200u);

    char state_buf[2048];
    /* Idle view Sm_B005 + real_carplay_busy=false -> carplay_active == 0 */
    snprintf(state_buf, sizeof(state_buf), "%sreal_carplay_busy=false\ncurrent_view=Sm_B005@82247b\n", big_pad);
    write_text_file(br_path, state_buf);
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Verify P2 200ms bridge file throttle caches within <200ms, while usb_apple stays 0ms real-time! */
    snprintf(state_buf, sizeof(state_buf), "%sreal_carplay_busy=true\ncurrent_view=Sm_B005@82247b\n", big_pad);
    write_text_file(br_path, state_buf);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false); /* throttled (<200ms since last read) */
    iccoa_vehicle_set_usb_apple_present(veh, true);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);  /* 0ms instant override despite warm cache! */
    iccoa_vehicle_set_usb_apple_present(veh, false);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Invalidate cache -> >1200B file with real_carplay_busy=true -> carplay_active == 1 */
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);

    /* >1200B file with real_carplay_busy=false but tail current_view=Cm_0409@82247b -> carplay_active == 1 */
    snprintf(state_buf, sizeof(state_buf), "%sreal_carplay_busy=false\ncurrent_view=Cm_0409@82247b\n", big_pad);
    write_text_file(br_path, state_buf);
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);

    /* Stale (>20s old) bridge state file MUST be ignored even if real_carplay_busy=true! */
    snprintf(state_buf, sizeof(state_buf), "%sreal_carplay_busy=true\ncurrent_view=Cm_0409@82247b\n", big_pad);
    write_text_file(br_path, state_buf);
    time_t old_t = time(NULL) - 60;
#ifdef _WIN32
    struct _utimbuf ub;
    ub.actime  = old_t;
    ub.modtime = old_t;
    CHECK(_utime(br_path, &ub) == 0);
#else
    struct utimbuf ub;
    ub.actime  = old_t;
    ub.modtime = old_t;
    CHECK(utime(br_path, &ub) == 0);
#endif
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Fresh idle file restored */
    snprintf(state_buf, sizeof(state_buf), "%sreal_carplay_busy=false\ncurrent_view=Sm_B005@82247b\n", big_pad);
    write_text_file(br_path, state_buf);
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* 7c. Passive physical USB Apple (0x05AC) presence takes effect immediately (0ms yield & resume) */
    iccoa_vehicle_set_usb_apple_present(veh, true);
    CHECK(iccoa_vehicle_is_usb_apple_present(veh) == true);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);

    iccoa_vehicle_set_usb_apple_present(veh, false);
    CHECK(iccoa_vehicle_is_usb_apple_present(veh) == false);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* 7d. v1.7: Fresh (<=15s) foreign /tmp/cluster_cp.state triggers CarPlay yield;
     * stale (>15s) foreign /tmp/cluster_cp.state interlocks HUD writes ONLY without locking out projection! */
    write_text_file(hud_path,
                    "@cluster_cp\nsession_active:b:true\nroute_state:n:1\nsource_name:s:Apple Maps\ncurrent_slot:n:0\n");
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);
    {
        time_t stale_t = time(NULL) - 60;
#ifdef _WIN32
        struct _utimbuf ub2;
        ub2.actime  = stale_t;
        ub2.modtime = stale_t;
        CHECK(_utime(hud_path, &ub2) == 0);
#else
        struct utimbuf ub2;
        ub2.actime  = stale_t;
        ub2.modtime = stale_t;
        CHECK(utime(hud_path, &ub2) == 0);
#endif
    }
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);
    iccoa_hud_nav_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.is_navigating = true;
    nav.operation     = "左转";
    nav.distance      = "200";
    nav.distance_unit = "m";
    nav.where         = "测试路";
    CHECK(iccoa_hud_update_nav(veh, &nav) == ICCOA_HUD_SKIPPED_CARPLAY);
    CHECK(iccoa_hud_clear(veh) == ICCOA_HUD_SKIPPED_CARPLAY);

    iccoa_vehicle_destroy(veh);
    remove(br_path);
    remove(hud_path);
}

/* ============================================================================
 * 12. Suite 8: v1.3 Regression — RTSP Status Code Guard (403/Empty Session),
 *              Touch Anti-Double-Tap / Anti-Stuck / Dual-Finger 261-262,
 *              and Unified Foreground / 4s Cold-Start Grace State Machine
 * ============================================================================ */

static void test_suite_v13_rtsp_status_touch_and_fg_state_machine(void) {
    const char *persist_dir = "build/test_v13_persist";
#ifdef _WIN32
    (void)_mkdir("build");
    (void)_mkdir(persist_dir);
#else
    (void)mkdir("build", 0755);
    (void)mkdir(persist_dir, 0755);
#endif
    remove("build/test_v13_persist/car_id.bin");
    remove("build/test_v13_persist/car_key.bin");
    remove("build/test_v13_persist/peers.bin");

    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    CHECK(cfg.fps == 30u);
    snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", persist_dir);

    iccoa_crypto_ctx_t car_crypto, phone_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, persist_dir) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.dsi_conn_id  = 0; /* verify P0-5 auto fallback default */
    acfg.start_worker = 0;
    iccoa_audio_t *audio = iccoa_audio_create(&acfg);
    CHECK(audio != NULL);
    CHECK(iccoa_audio_get_active_conn(audio) == ICCOA_AUDIO_DEFAULT_CONN);

    iccoa_nvdec_t *nvdec = iccoa_nvdec_create(NULL);
    CHECK(nvdec != NULL);

    mock_aoa_pipe_t pipe;
    pipe_init(&pipe);
    iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

    iccoa_session_config_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                  = &cfg;
    sopts.crypto               = &car_crypto;
    sopts.nvdec                = nvdec;
    sopts.audio                = audio;
    sopts.disable_bridge_flags = true;
    sopts.view_grace_ms        = 60u; /* short grace for deterministic timeout test */

    iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
    CHECK(sess != NULL);

    /* Establish AUTH(ch=12) + CONTROL(ch=2) + RTSP(ch=3) + UIBC(ch=5) */
    const uint32_t CH_AUTH = 12u;
    uint32_t ch_ctrl = 0u, ch_rtsp = 0u, ch_uibc = 0u;

    phone_send_ch1_create(&pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
    phone_send_ch1_create(&pipe, ICCOA_PORT_UIBC, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
    drain_car_poll(sess);
    acc_pq_clear(&pipe.car_to_phone);

    phone_send_ch1_create(&pipe, ICCOA_PORT_AUTH, (int32_t)CH_AUTH, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
    drain_car_poll(sess);

    /* Perform full AUTH */
    iccoa_p256_keypair_t phone_auth_kp, phone_eph;
    uint8_t phone_nonce[32];
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_auth_kp) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_eph) == ICCOA_OK);
    CHECK(iccoa_crypto_random(&phone_crypto, phone_nonce, sizeof(phone_nonce)) == ICCOA_OK);

    iccoa_pb_auth_request_t areq;
    memset(&areq, 0, sizeof(areq));
    areq.version        = ICCOA_PROTO_VER_1_7;
    areq.has_work_modes = true;
    areq.work_modes     = 781;
    memcpy(areq.auth_pk, phone_auth_kp.pub, 64);
    areq.auth_pk_len = 64;
    CHECK(iccoa_crypto_pin_hmac((const uint8_t *)cfg.usb_pin, strlen(cfg.usb_pin),
                                phone_nonce, 32, phone_auth_kp.pub, 64, areq.auth_pk_hmac) == ICCOA_OK);
    areq.auth_pk_hmac_len = 32;
    memcpy(areq.agreement_pk, phone_eph.pub, 64);
    areq.agreement_pk_len = 64;
    uint8_t psign[96];
    memcpy(psign, phone_eph.pub, 64);
    memcpy(psign + 64, phone_nonce, 32);
    CHECK(iccoa_crypto_ecdsa_sign(&phone_crypto, &phone_auth_kp, psign, 96,
                                  areq.agreement_pk_sig, sizeof(areq.agreement_pk_sig),
                                  &areq.agreement_pk_sig_len) == ICCOA_OK);
    memcpy(areq.random, phone_nonce, 32);
    areq.random_len = 32;
    memcpy(areq.id, "V13-TEST-S26U", 13);
    areq.id_len = 13;
    snprintf(areq.model, sizeof(areq.model), "SM-S9480");
    areq.user_confirmed = true;

    uint8_t pb_buf[1024], pkt_buf[1100];
    size_t pb_len = 0, pkt_len = 0;
    CHECK(iccoa_pb_encode_auth_request(&areq, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    iccoa_ucar_header_t ahdr;
    memset(&ahdr, 0, sizeof(ahdr));
    ahdr.seq = 1u; ahdr.timestamp = 1765001000u; ahdr.source = ICCOA_SRC_PHONE;
    ahdr.data_format = ICCOA_FMT_PB3; ahdr.msg_type = ICCOA_MSG_REQ;
    ahdr.category = ICCOA_CAT_AUTH; ahdr.method = ICCOA_AUTH_METHOD_REQUEST;
    CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
    phone_send_mux_frame(&pipe, CH_AUTH, pkt_buf, pkt_len);
    drain_car_poll(sess);

    uint32_t rch = 0;
    uint8_t rbuf[2048];
    size_t rlen = 0;
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
    iccoa_pb_auth_response_t ares;
    CHECK(iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &ares) == ICCOA_OK);
    uint8_t shared[32], session_key[16];
    CHECK(iccoa_crypto_ecdh_shared(&phone_crypto, &phone_eph, ares.agreement_pk, shared) == ICCOA_OK);
    CHECK(iccoa_crypto_derive_session_key(shared, phone_nonce, ares.random, session_key) == ICCOA_OK);

    const char *cinfo = "v13-ok";
    uint8_t gcm_out[128];
    size_t gcm_len = 0;
    CHECK(iccoa_gcm_encrypt_payload(&phone_crypto, session_key,
                                    (const uint8_t *)cinfo, strlen(cinfo),
                                    gcm_out, sizeof(gcm_out), &gcm_len) == ICCOA_OK);
    iccoa_pb_auth_confirm_t acfm = { gcm_out, gcm_len };
    CHECK(iccoa_pb_encode_auth_confirm(&acfm, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    ahdr.seq = 2u; ahdr.msg_type = ICCOA_MSG_SEND; ahdr.method = ICCOA_AUTH_METHOD_CONFIRM;
    CHECK(iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) == ICCOA_OK);
    phone_send_mux_frame(&pipe, CH_AUTH, pkt_buf, pkt_len);
    drain_car_poll(sess);

    phone_send_ch1_create(&pipe, ICCOA_PORT_CONTROL, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
    drain_car_poll(sess);
    for (int i = 0; i < 3; i++) {
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
        iccoa_mux_create_sock_msg_t m;
        CHECK(iccoa_mux_unpack_create_sock(rbuf, &m) == ICCOA_OK);
        if (m.port == ICCOA_PORT_CONTROL) ch_ctrl = (uint32_t)m.channel_id;
        if (m.port == ICCOA_PORT_RTSP)    ch_rtsp = (uint32_t)m.channel_id;
        if (m.port == ICCOA_PORT_UIBC)    ch_uibc = (uint32_t)m.channel_id;
    }
    CHECK(ch_ctrl != 0u && ch_rtsp != 0u && ch_uibc != 0u);

    /* ---- 8a. RTSP M3 capabilities + M6 403 Forbidden + M6 missing Session + valid M6/M7 ---- */
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
    drain_car_poll(sess);
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M1 200 OK */
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M2 OPTIONS (CSeq=1) */

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0\r\n\r\n";
    const char *m3_b  = "wfd_video_formats\r\n";
    char m3_q[256];
    snprintf(m3_q, sizeof(m3_q),
             "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m3_b), m3_b);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m3_q, strlen(m3_q));
    drain_car_poll(sess);
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
    rbuf[rlen] = '\0';
    CHECK(strstr((char *)rbuf, "wfd_video_formats: 28 00 03 7F ") != NULL);
    CHECK(strstr((char *)rbuf, "fps=30") != NULL);
    CHECK(strstr((char *)rbuf, "ovm_control_capability") == NULL);

    const char *m5_b = "wfd_trigger_method: SETUP\r\n";
    char m5_setup[256];
    snprintf(m5_setup, sizeof(m5_setup),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_b), m5_b);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5_setup, strlen(m5_setup));
    drain_car_poll(sess);
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M5 200 OK */
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M6 SETUP (CSeq=2) */
    rbuf[rlen] = '\0';
    CHECK(strncmp((char *)rbuf, "SETUP ", 6) == 0);

    /* Inject S26U's real failure response: 403 Forbidden (NO Session header) -> MUST NOT send M7 PLAY! */
    const char *m6_403 = "RTSP/1.0 403 Forbidden\r\nCSeq: 2\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_403, strlen(m6_403));
    drain_car_poll(sess);
    CHECK(!phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
    iccoa_session_stats_t st;
    iccoa_session_get_stats(sess, &st);
    CHECK(!st.rtsp_playing && !st.video_active && st.rtsp_m6_403 && !st.rtsp_m6_ok);

    /* Inject 200 OK with missing Session header -> MUST NOT fabricate "Session: 1" or send M7 PLAY! */
    const char *m6_nosess = "RTSP/1.0 200 OK\r\nCSeq: 2\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_nosess, strlen(m6_nosess));
    drain_car_poll(sess);
    CHECK(!phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
    iccoa_session_get_stats(sess, &st);
    CHECK(!st.rtsp_playing && !st.rtsp_m6_ok);

    /* Now inject valid M6 200 OK + Session: 123456 -> MUST emit M7 PLAY (CSeq=3, Session: 123456) */
    const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: 123456\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
    drain_car_poll(sess);
    CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
    rbuf[rlen] = '\0';
    CHECK(rch == ch_rtsp && strncmp((char *)rbuf, "PLAY ", 5) == 0);
    CHECK(strstr((char *)rbuf, "Session: 123456\r\n") != NULL);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.rtsp_m6_ok);

    /* M7 error response (454) -> MUST NOT set rtsp_playing */
    const char *m7_454 = "RTSP/1.0 454 Session Not Found\r\nCSeq: 3\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_454, strlen(m7_454));
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(!st.rtsp_playing);

    /* M7 200 OK -> streaming active + pre-armed video_active! */
    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 123456\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.rtsp_playing && st.state == ICCOA_SESS_STREAMING && st.video_active);

    /* ---- 8b. Touch state machine: anti-double-tap, isolated TAP, all terminals, dual 261/262 ---- */
    iccoa_udp_pkt_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.magic = ICCOA_VEHICLE_UDP_MAGIC;

    /* P2878 single click sequence: PRESS(4,g1=1) -> TAP(1,g1=0) MUST produce ONLY 1x DOWN(0) + 1x UP(1)! */
    tp.type = ICCOA_UDP_TYPE_PRESS; tp.g1 = 1; tp.rel_x = 500; tp.rel_y = 300;
    iccoa_session_on_touch(sess, &tp);
    tp.type = ICCOA_UDP_TYPE_TAP;   tp.g1 = 0; tp.rel_x = 500; tp.rel_y = 300;
    iccoa_session_on_touch(sess, &tp);

    int down_cnt = 0, up_cnt = 0, other_cnt = 0;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        rbuf[rlen] = '\0';
        CHECK(rch == ch_uibc);
        if (strstr((char *)rbuf, "\"action\":0,") != NULL) down_cnt++;
        else if (strstr((char *)rbuf, "\"action\":1,") != NULL) up_cnt++;
        else other_cnt++;
    }
    CHECK(down_cnt == 1 && up_cnt == 1 && other_cnt == 0);

    /* Isolated TAP(1,g1=0) with NO preceding PRESS MUST synthesize 1x DOWN(0) + 1x UP(1) */
    tp.type = ICCOA_UDP_TYPE_TAP; tp.g1 = 0; tp.rel_x = 700; tp.rel_y = 400;
    iccoa_session_on_touch(sess, &tp);
    down_cnt = 0; up_cnt = 0; other_cnt = 0;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        rbuf[rlen] = '\0';
        CHECK(rch == ch_uibc);
        if (strstr((char *)rbuf, "\"action\":0,") != NULL) down_cnt++;
        else if (strstr((char *)rbuf, "\"action\":1,") != NULL) up_cnt++;
        else other_cnt++;
    }
    CHECK(down_cnt == 1 && up_cnt == 1 && other_cnt == 0);

    /* All non-RELEASE terminal types {2, 12, 17, 19, 20, 21} + DRAG(g1=0) MUST cleanly emit UP(1) */
    const int32_t term_types[] = { 2, 12, 17, 19, 20, 21 };
    for (size_t ti = 0; ti < ICCOA_ARRAY_LEN(term_types); ti++) {
        tp.type = ICCOA_UDP_TYPE_PRESS; tp.g1 = 1; tp.rel_x = 400; tp.rel_y = 200;
        iccoa_session_on_touch(sess, &tp);
        tp.type = term_types[ti]; tp.g1 = 1;
        iccoa_session_on_touch(sess, &tp);
        down_cnt = 0; up_cnt = 0;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
            rbuf[rlen] = '\0';
            if (rch == ch_uibc) {
                if (strstr((char *)rbuf, "\"action\":0,") != NULL) down_cnt++;
                else if (strstr((char *)rbuf, "\"action\":1,") != NULL) up_cnt++;
            }
        }
        CHECK(down_cnt == 1 && up_cnt == 1);
    }

    /* DRAG with g1=0 MUST also release touch */
    tp.type = ICCOA_UDP_TYPE_PRESS; tp.g1 = 1; tp.rel_x = 420; tp.rel_y = 220;
    iccoa_session_on_touch(sess, &tp);
    tp.type = ICCOA_UDP_TYPE_DRAG;  tp.g1 = 0; tp.rel_x = 440; tp.rel_y = 230;
    iccoa_session_on_touch(sess, &tp);
    down_cnt = 0; up_cnt = 0;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        rbuf[rlen] = '\0';
        if (rch == ch_uibc) {
            if (strstr((char *)rbuf, "\"action\":0,") != NULL) down_cnt++;
            else if (strstr((char *)rbuf, "\"action\":1,") != NULL) up_cnt++;
        }
    }
    CHECK(down_cnt == 1 && up_cnt == 1);

    /* Dual-finger pinch exact action sequence: 0 -> 261 -> 2 -> 262 -> 1 */
    tp.type = ICCOA_UDP_TYPE_RAW2; tp.g1 = 2; tp.rel_x = 836; tp.rel_y = 374; tp.p1 = 30; tp.p2 = 45;
    iccoa_session_on_touch(sess, &tp);
    tp.p1 = 50;
    iccoa_session_on_touch(sess, &tp);
    tp.type = ICCOA_UDP_TYPE_RELEASE; tp.g1 = 0;
    iccoa_session_on_touch(sess, &tp);

    int seq_actions[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    int seq_n = 0;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        rbuf[rlen] = '\0';
        CHECK(rch == ch_uibc);
        int act = -1;
        const char *ap = strstr((char *)rbuf, "\"action\":");
        if (ap) act = atoi(ap + 9);
        if (seq_n < 8) seq_actions[seq_n++] = act;
    }
    CHECK(seq_n == 5);
    CHECK(seq_actions[0] == 0);
    CHECK(seq_actions[1] == 261);
    CHECK(seq_actions[2] == 2);
    CHECK(seq_actions[3] == 262);
    CHECK(seq_actions[4] == 1);

    /* ---- 8c. Cold-start grace expiry + stuck-touch auto-release on background + orthogonal occlusion ---- */
    /* Within 60ms grace: VIEW_RECT(0) ignored */
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    CHECK(!phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground == true && st.view_occluded == false);

    /* Leave dual-finger down, wait past 60ms grace, then VIEW_RECT(0):
     * MUST immediately auto-release 262+1 (zero stuck touch!), hold foreground during <800ms debounce,
     * and emit Background after >=800ms persistent occlusion! */
    tp.type = ICCOA_UDP_TYPE_RAW2; tp.g1 = 2; tp.rel_x = 800; tp.rel_y = 350; tp.p1 = 25; tp.p2 = 0;
    iccoa_session_on_touch(sess, &tp);
    acc_pq_clear(&pipe.car_to_phone);

    iccoa_sleep_ms(80u);
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    bool rel_262 = false, rel_1 = false, got_bg = false, got_fg = false;
    uint8_t dec[2048];
    size_t dec_len = 0;
    iccoa_ucar_header_t rhdr;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        if (rch == ch_uibc) {
            rbuf[rlen] = '\0';
            if (strstr((char *)rbuf, "\"action\":262,") != NULL) rel_262 = true;
            if (strstr((char *)rbuf, "\"action\":1,") != NULL)   rel_1   = true;
        } else if (rch == ch_ctrl &&
                   iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
                   iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
                   rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
            got_bg = true;
        }
    }
    CHECK(rel_262 && rel_1 && !got_bg);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground && !st.view_occluded && st.view_hide_pending);

    /* Advance past 800ms debounce -> Background emitted now */
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 850u) == ICCOA_OK);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        if (rch == ch_ctrl &&
            iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
            iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
            rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) {
            got_bg = true;
        }
    }
    CHECK(got_bg);

    /* Compound occlusion: reverse_gear=1 while view_occluded=1 -> no dup BG;
     * reverse_gear=0 while still view_occluded=1 -> MUST stay BG;
     * VIEW_RECT(1) -> NOW flips to FG! */
    iccoa_vehicle_status_t vst;
    memset(&vst, 0, sizeof(vst));
    vst.valid = 1; vst.effective_night = 0; vst.reverse_gear = 1; vst.active_ent_conn = 160;
    iccoa_session_on_vehicle_status(sess, &vst);
    /* Drain day_night if emitted; assert zero BG/FG */
    got_bg = false; got_fg = false;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch == ch_ctrl &&
            iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
            iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK) {
            if (rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND) got_bg = true;
            if (rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) got_fg = true;
        }
    }
    CHECK(!got_bg && !got_fg);

    vst.reverse_gear = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    CHECK(!phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
    iccoa_session_get_stats(sess, &st);
    CHECK(!st.foreground && !st.veh_occluded && st.view_occluded);

    iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
    got_fg = false;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch == ch_ctrl &&
            iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
            iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK &&
            rhdr.method == ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND) {
            got_fg = true;
        }
    }
    CHECK(got_fg);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground && !st.veh_occluded && !st.view_occluded);

    iccoa_session_destroy(sess);
    pipe_free(&pipe);
    iccoa_nvdec_destroy(nvdec);
    iccoa_audio_destroy(audio);
    iccoa_crypto_free(&car_crypto);
    iccoa_crypto_free(&phone_crypto);
}

/* ============================================================================
 * 13. Suite 9: v1.4 Non-Blocking RTSP Settling Delay Gate (800ms/1500ms) +
 *              Stage 0 / Stage 1 / Stage 2 M3 Profile + M6 403/OK Stats
 * ============================================================================ */

static bool v14_do_auth_and_control(iccoa_session_t *sess,
                                    mock_aoa_pipe_t *pipe,
                                    const iccoa_config_t *cfg,
                                    iccoa_crypto_ctx_t *phone_crypto,
                                    bool pre_announce_rtsp_uibc,
                                    bool control_before_confirm,
                                    uint8_t out_session_key[16],
                                    uint32_t *out_ch_ctrl) {
    const uint32_t CH_AUTH = 12u;
    if (pre_announce_rtsp_uibc) {
        phone_send_ch1_create(pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        phone_send_ch1_create(pipe, ICCOA_PORT_UIBC, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(sess);
        acc_pq_clear(&pipe->car_to_phone);
    }

    phone_send_ch1_create(pipe, ICCOA_PORT_AUTH, (int32_t)CH_AUTH, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
    drain_car_poll(sess);

    iccoa_p256_keypair_t phone_auth_kp, phone_eph;
    uint8_t phone_nonce[32];
    if (iccoa_crypto_p256_gen_keypair(phone_crypto, &phone_auth_kp) != ICCOA_OK) return false;
    if (iccoa_crypto_p256_gen_keypair(phone_crypto, &phone_eph) != ICCOA_OK) return false;
    if (iccoa_crypto_random(phone_crypto, phone_nonce, sizeof(phone_nonce)) != ICCOA_OK) return false;

    iccoa_pb_auth_request_t areq;
    memset(&areq, 0, sizeof(areq));
    areq.version        = ICCOA_PROTO_VER_1_7;
    areq.has_work_modes = true;
    areq.work_modes     = 781;
    memcpy(areq.auth_pk, phone_auth_kp.pub, 64);
    areq.auth_pk_len = 64;
    if (iccoa_crypto_pin_hmac((const uint8_t *)cfg->usb_pin, strlen(cfg->usb_pin),
                              phone_nonce, 32, phone_auth_kp.pub, 64, areq.auth_pk_hmac) != ICCOA_OK) {
        return false;
    }
    areq.auth_pk_hmac_len = 32;
    memcpy(areq.agreement_pk, phone_eph.pub, 64);
    areq.agreement_pk_len = 64;
    uint8_t psign[96];
    memcpy(psign, phone_eph.pub, 64);
    memcpy(psign + 64, phone_nonce, 32);
    if (iccoa_crypto_ecdsa_sign(phone_crypto, &phone_auth_kp, psign, 96,
                                areq.agreement_pk_sig, sizeof(areq.agreement_pk_sig),
                                &areq.agreement_pk_sig_len) != ICCOA_OK) {
        return false;
    }
    memcpy(areq.random, phone_nonce, 32);
    areq.random_len = 32;
    memcpy(areq.id, "V14-S26U-TEST", 13);
    areq.id_len = 13;
    snprintf(areq.model, sizeof(areq.model), "SM-S9480");
    areq.user_confirmed = true;

    uint8_t pb_buf[1024], pkt_buf[1100];
    size_t pb_len = 0, pkt_len = 0;
    if (iccoa_pb_encode_auth_request(&areq, pb_buf, sizeof(pb_buf), &pb_len) != ICCOA_OK) return false;
    iccoa_ucar_header_t ahdr;
    memset(&ahdr, 0, sizeof(ahdr));
    ahdr.seq = 1u; ahdr.timestamp = 1765002000u; ahdr.source = ICCOA_SRC_PHONE;
    ahdr.data_format = ICCOA_FMT_PB3; ahdr.msg_type = ICCOA_MSG_REQ;
    ahdr.category = ICCOA_CAT_AUTH; ahdr.method = ICCOA_AUTH_METHOD_REQUEST;
    if (iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) != ICCOA_OK) return false;
    phone_send_mux_frame(pipe, CH_AUTH, pkt_buf, pkt_len);
    drain_car_poll(sess);

    uint32_t rch = 0;
    uint8_t rbuf[2048];
    size_t rlen = 0;
    if (!phone_recv_mux_frame(pipe, &rch, rbuf, sizeof(rbuf), &rlen)) return false;
    iccoa_pb_auth_response_t ares;
    if (iccoa_pb_decode_auth_response(rbuf + 20u, rlen - 20u, &ares) != ICCOA_OK) return false;
    uint8_t shared[32];
    if (iccoa_crypto_ecdh_shared(phone_crypto, &phone_eph, ares.agreement_pk, shared) != ICCOA_OK) return false;
    if (iccoa_crypto_derive_session_key(shared, phone_nonce, ares.random, out_session_key) != ICCOA_OK) return false;

    *out_ch_ctrl = 0u;
    if (control_before_confirm) {
        /* Exact S26U real-car timeline: CONTROL(57219) binds ~5ms BEFORE AuthConfirm arrives! */
        phone_send_ch1_create(pipe, ICCOA_PORT_CONTROL, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);
        if (!phone_recv_mux_frame(pipe, &rch, rbuf, sizeof(rbuf), &rlen)) return false;
        if (rch != ICCOA_MUX_CH_CONTROL_MUX || rlen != 10u) return false;
        iccoa_mux_create_sock_msg_t cm;
        if (iccoa_mux_unpack_create_sock(rbuf, &cm) != ICCOA_OK) return false;
        if (cm.port != ICCOA_PORT_CONTROL || cm.socket_type != ICCOA_MUX_SOCK_TYPE_CLIENT) return false;
        *out_ch_ctrl = (uint32_t)cm.channel_id;
    }

    const char *cinfo = "v14-s26u-ok";
    uint8_t gcm_out[128];
    size_t gcm_len = 0;
    if (iccoa_gcm_encrypt_payload(phone_crypto, out_session_key,
                                  (const uint8_t *)cinfo, strlen(cinfo),
                                  gcm_out, sizeof(gcm_out), &gcm_len) != ICCOA_OK) {
        return false;
    }
    iccoa_pb_auth_confirm_t acfm = { gcm_out, gcm_len };
    if (iccoa_pb_encode_auth_confirm(&acfm, pb_buf, sizeof(pb_buf), &pb_len) != ICCOA_OK) return false;
    ahdr.seq = 2u; ahdr.msg_type = ICCOA_MSG_SEND; ahdr.method = ICCOA_AUTH_METHOD_CONFIRM;
    if (iccoa_ucar_build_packet(pkt_buf, sizeof(pkt_buf), &ahdr, pb_buf, pb_len, &pkt_len) != ICCOA_OK) return false;
    phone_send_mux_frame(pipe, CH_AUTH, pkt_buf, pkt_len);
    drain_car_poll(sess);

    if (!control_before_confirm) {
        phone_send_ch1_create(pipe, ICCOA_PORT_CONTROL, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);
        if (!phone_recv_mux_frame(pipe, &rch, rbuf, sizeof(rbuf), &rlen)) return false;
        if (rch != ICCOA_MUX_CH_CONTROL_MUX || rlen != 10u) return false;
        iccoa_mux_create_sock_msg_t cm;
        if (iccoa_mux_unpack_create_sock(rbuf, &cm) != ICCOA_OK) return false;
        if (cm.port != ICCOA_PORT_CONTROL || cm.socket_type != ICCOA_MUX_SOCK_TYPE_CLIENT) return false;
        *out_ch_ctrl = (uint32_t)cm.channel_id;
    }

    return (*out_ch_ctrl != 0u);
}

static void test_suite_v14_rtsp_delay_gate_and_adaptive_stages(void) {
    const char *persist_dir = "build/test_v14_persist";
#ifdef _WIN32
    (void)_mkdir("build");
    (void)_mkdir(persist_dir);
#else
    (void)mkdir("build", 0755);
    (void)mkdir(persist_dir, 0755);
#endif
    remove("build/test_v14_persist/car_id.bin");
    remove("build/test_v14_persist/car_key.bin");
    remove("build/test_v14_persist/peers.bin");

    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", persist_dir);

    iccoa_crypto_ctx_t car_crypto, phone_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, persist_dir) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    /* ---- 9a. Full S26U 800ms non-blocking delay gate -> M1..M7 -> RTP -> UIBC ---- */
    {
        iccoa_nvdec_t *nvdec = iccoa_nvdec_create(NULL);
        CHECK(nvdec != NULL);
        iccoa_audio_config_t acfg;
        memset(&acfg, 0, sizeof(acfg));
        acfg.start_worker = 0;
        iccoa_audio_t *audio = iccoa_audio_create(&acfg);
        CHECK(audio != NULL);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                    = &cfg;
        sopts.crypto                 = &car_crypto;
        sopts.nvdec                  = nvdec;
        sopts.audio                  = audio;
        sopts.disable_bridge_flags   = true;
        sopts.rtsp_activate_delay_ms = ICCOA_DEFAULT_RTSP_DELAY_MS; /* 800ms */
        sopts.wfd_disable_audio      = false;
        sopts.wfd_omit_car_mode      = false;
        sopts.wfd_profile_stage      = 0;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);
        iccoa_mux_t *mux = iccoa_session_get_mux(sess);

        uint8_t session_key[16];
        uint32_t ch_ctrl = 0u;
        /* Exact S26U order: pre-AUTH 7236/4321, CONTROL binds 5ms before AuthConfirm */
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &phone_crypto,
                                      true, true, session_key, &ch_ctrl));
        uint64_t t_ready = iccoa_monotonic_ms();

        /* Immediately after AUTH+CONTROL: 7236 & 4321 MUST still be deferred (0 frames emitted!) */
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == true);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_RTSP) == 0u);
        CHECK(iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_UIBC) == 0u);

        /* Inside 800ms window (t+200ms, t+750ms): MUST NOT activate yet, while CONTROL stays responsive! */
        CHECK(iccoa_session_tick(sess, t_ready + 200u) == ICCOA_OK);
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);

        /* Non-blocking verification: phone sends SEND_SYNC(3) CONTROL message during settling window -> 0ms ACK! */
        CHECK(phone_send_ucar_enc(&pipe, &phone_crypto, session_key, ch_ctrl,
                                  ICCOA_CAT_CONTROL, 22u /* BluetoothMacInfo */,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 701u, NULL, 0u) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, 701u));
        CHECK(pipe.car_to_phone.count == 0u);

        CHECK(iccoa_session_tick(sess, t_ready + 750u) == ICCOA_OK);
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == true);

        /* At t+800ms: tick MUST automatically open control_ready & activate 7236(ch=3) and 4321(ch=5)! */
        CHECK(iccoa_session_tick(sess, t_ready + 800u) == ICCOA_OK);
        uint32_t ch_rtsp = 0u, ch_uibc = 0u;
        uint32_t rch = 0u;
        uint8_t rbuf[2048];
        size_t rlen = 0u;
        for (int i = 0; i < 2; i++) {
            CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen));
            CHECK(rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(rbuf, &m) == ICCOA_OK);
            CHECK(m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT);
            if (m.port == ICCOA_PORT_RTSP) ch_rtsp = (uint32_t)m.channel_id;
            if (m.port == ICCOA_PORT_UIBC) ch_uibc = (uint32_t)m.channel_id;
        }
        CHECK(ch_rtsp == 3u && ch_uibc == 5u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == false);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == false);

        /* Run full RTSP M1..M7 -> RTP -> UIBC on the delayed-activated channels */
        const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
        drain_car_poll(sess);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M1 200 OK */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M2 OPTIONS */

        const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0\r\n\r\n";
        const char *m3_b  = "wfd_car_display_mode\r\nwfd_video_formats\r\nwfd_audio_codecs\r\n";
        char m3_q[320];
        snprintf(m3_q, sizeof(m3_q),
                 "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
                 "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m3_b), m3_b);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m3_q, strlen(m3_q));
        drain_car_poll(sess);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        CHECK(strstr((char *)rbuf, "wfd_car_display_mode: mode=0;display=1664:736;dpi=240;fps=30\r\n") != NULL);
        CHECK(strstr((char *)rbuf, "wfd_video_formats: 28 00 03 7F FFFFFFFF FFFFFFFF FFFFFFFF 00 0000 0000 00 none none\r\n") != NULL);
        CHECK(strstr((char *)rbuf, "wfd_audio_codecs: AAC 0000000F 00\r\n") != NULL);

        const char *m4_b = "wfd_video_formats: 28 00 03 02 00000020 00000000 00000000 00 0000 0000 00 none none\r\n"
                           "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n";
        char m4_q[384];
        snprintf(m4_q, sizeof(m4_q),
                 "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\n"
                 "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m4_b), m4_b);
        const char *m5_b = "wfd_trigger_method: SETUP\r\n";
        char m5_q[256];
        snprintf(m5_q, sizeof(m5_q),
                 "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\n"
                 "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m5_b), m5_b);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m4_q, strlen(m4_q));
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5_q, strlen(m5_q));
        drain_car_poll(sess);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M4 200 OK */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M5 200 OK */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M6 SETUP */
        rbuf[rlen] = '\0';
        CHECK(strncmp((char *)rbuf, "SETUP rtsp://127.0.0.1/wfd1.0/streamid=0", 40) == 0);

        const uint32_t CH_RTP = 4u;
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTP, (int32_t)CH_RTP, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
        const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: 424242\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
        drain_car_poll(sess);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M7 PLAY */
        rbuf[rlen] = '\0';
        CHECK(strncmp((char *)rbuf, "PLAY ", 5) == 0 && strstr((char *)rbuf, "Session: 424242") != NULL);

        const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 424242\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
        drain_car_poll(sess);

        /* Feed one RTP/MPEG-TS packet + send one UIBC tap to verify complete E2E path */
        uint8_t pat_pkt[188];
        uint8_t pat[17] = {
            0x00, 0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00,
            0x00, 0x01, 0xE1, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        build_ts_packet(pat_pkt, 0x0000u, 1, 0, pat, sizeof(pat));
        uint8_t rtp_tcp[256];
        size_t rtp_len = wrap_rtp_tcp(rtp_tcp, sizeof(rtp_tcp), 1u, 90000u, 1, pat_pkt, sizeof(pat_pkt));
        phone_send_mux_frame(&pipe, CH_RTP, rtp_tcp, rtp_len);
        drain_car_poll(sess);

        iccoa_udp_pkt_t tp;
        memset(&tp, 0, sizeof(tp));
        tp.magic = ICCOA_VEHICLE_UDP_MAGIC;
        tp.type  = ICCOA_UDP_TYPE_TAP;
        tp.g1    = 0;
        tp.rel_x = 500;
        tp.rel_y = 300;
        iccoa_session_on_touch(sess, &tp);
        int uibc_got = 0;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
            if (rch == ch_uibc) uibc_got++;
        }
        CHECK(uibc_got == 2); /* DOWN + UP */

        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.rtsp_m6_ok == true && st.rtsp_m6_403 == false && st.rtsp_playing == true);
        CHECK(st.rtp_chunks_rx == 1u && st.uibc_events_tx == 2u);

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_audio_destroy(audio);
        iccoa_nvdec_destroy(nvdec);
    }

    /* ---- 9b. Boundary: non-Samsung phone announcing 7236/4321 DURING 800ms settling window ---- */
    {
        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                    = &cfg;
        sopts.crypto                 = &car_crypto;
        sopts.disable_bridge_flags   = true;
        sopts.rtsp_activate_delay_ms = 800u;
        sopts.wfd_profile_stage      = 0;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);
        iccoa_mux_t *mux = iccoa_session_get_mux(sess);

        uint8_t session_key[16];
        uint32_t ch_ctrl = 0u;
        /* Phone does NOT announce 7236/4321 pre-AUTH; completes AUTH then CONTROL first */
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &phone_crypto,
                                      false, false, session_key, &ch_ctrl));
        uint64_t t_ready = iccoa_monotonic_ms();

        /* Inside 800ms window, phone now announces 7236 & 4321 SERVER(1) -> MUST still be deferred! */
        CHECK(iccoa_session_tick(sess, t_ready + 150u) == ICCOA_OK);
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        phone_send_ch1_create(&pipe, ICCOA_PORT_UIBC, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(sess);

        /* Drain any RTP SERVER request, assert ZERO 7236/4321 CLIENT(2) emitted prematurely! */
        uint32_t rch = 0u;
        uint8_t rbuf[128];
        size_t rlen = 0u;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            CHECK(rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(rbuf, &m) == ICCOA_OK);
            CHECK(m.port == ICCOA_PORT_RTP && m.socket_type == ICCOA_MUX_SOCK_TYPE_SERVER);
        }
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_UIBC) == true);

        CHECK(iccoa_session_tick(sess, t_ready + 780u) == ICCOA_OK);
        CHECK(pipe.car_to_phone.count == 0u);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);

        /* At t+800ms: both late-arriving ports activate together! */
        CHECK(iccoa_session_tick(sess, t_ready + 800u) == ICCOA_OK);
        bool got_rtsp = false, got_uibc = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            CHECK(rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u);
            iccoa_mux_create_sock_msg_t m;
            CHECK(iccoa_mux_unpack_create_sock(rbuf, &m) == ICCOA_OK);
            CHECK(m.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT);
            if (m.port == ICCOA_PORT_RTSP && m.channel_id == 3) got_rtsp = true;
            if (m.port == ICCOA_PORT_UIBC && m.channel_id == 5) got_uibc = true;
        }
        CHECK(got_rtsp && got_uibc);

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
    }

    /* ---- 9c. Stage 0 / Stage 1 / Stage 2 M3 capability payloads + rtsp_m6_403 / rtsp_m6_ok ---- */
    for (int stage = 0; stage < 3; stage++) {
        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        uint32_t expect_delay = (stage == 0) ? 800u : 1500u;
        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                    = &cfg;
        sopts.crypto                 = &car_crypto;
        sopts.disable_bridge_flags   = true;
        sopts.rtsp_activate_delay_ms = expect_delay;
        sopts.wfd_disable_audio      = (stage >= 1);
        sopts.wfd_omit_car_mode      = (stage >= 2);
        sopts.wfd_profile_stage      = stage;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);
        iccoa_mux_t *mux = iccoa_session_get_mux(sess);

        uint8_t session_key[16];
        uint32_t ch_ctrl = 0u;
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &phone_crypto,
                                      true, true, session_key, &ch_ctrl));
        uint64_t t_ready = iccoa_monotonic_ms();

        /* Gate held until exact expect_delay (800ms for stage 0, 1500ms for stage 1/2) */
        CHECK(iccoa_session_tick(sess, t_ready + expect_delay - 20u) == ICCOA_OK);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == true);
        CHECK(iccoa_session_tick(sess, t_ready + expect_delay) == ICCOA_OK);
        CHECK(iccoa_mux_is_port_deferred(mux, ICCOA_PORT_RTSP) == false);

        uint32_t ch_rtsp = iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_RTSP);
        CHECK(ch_rtsp == 3u);
        acc_pq_clear(&pipe.car_to_phone);

        /* Drive M1 -> M2 -> M3 */
        const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
        drain_car_poll(sess);
        acc_pq_clear(&pipe.car_to_phone);

        const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0\r\n\r\n";
        const char *m3_b  = "wfd_video_formats\r\nwfd_audio_codecs\r\n";
        char m3_q[256];
        snprintf(m3_q, sizeof(m3_q),
                 "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
                 "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m3_b), m3_b);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m3_q, strlen(m3_q));
        drain_car_poll(sess);

        uint32_t rch = 0u;
        uint8_t rbuf[2048];
        size_t rlen = 0u;
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
        rbuf[rlen] = '\0';
        const char *m3_txt = (const char *)rbuf;

        /* Common guardrails across all 3 stages */
        CHECK(strstr(m3_txt, "ovm_control_capability") == NULL);
        CHECK(strstr(m3_txt, "LPCM") == NULL);
        CHECK(strstr(m3_txt, "MultiTouch") != NULL);

        /* Verify exact 64B wfd_video_formats length (libheycastcore parseFormatSpec CHECK_LE >= 64B!) */
        const char *vf_key = "wfd_video_formats: ";
        const char *vf_pos = strstr(m3_txt, vf_key);
        CHECK(vf_pos != NULL);
        const char *vf_val = vf_pos + strlen(vf_key);
        const char *vf_end = strstr(vf_val, "\r\n");
        CHECK(vf_end != NULL);
        size_t vf_len = (size_t)(vf_end - vf_val);
        CHECK(vf_len == 64u);

        if (stage == 0) {
            CHECK(strstr(m3_txt, "wfd_car_display_mode: mode=0;display=1664:736;dpi=240;fps=30\r\n") != NULL);
            CHECK(strncmp(vf_val, "28 00 03 7F FFFFFFFF FFFFFFFF FFFFFFFF 00 0000 0000 00 none none", 64u) == 0);
            CHECK(strstr(m3_txt, "wfd_audio_codecs: AAC 0000000F 00\r\n") != NULL);
        } else if (stage == 1) {
            CHECK(strstr(m3_txt, "wfd_car_display_mode: mode=0;display=1664:736;dpi=240;fps=30\r\n") != NULL);
            CHECK(strncmp(vf_val, "28 00 03 7F FFFFFFFF FFFFFFFF FFFFFFFF 00 0000 0000 00 none none", 64u) == 0);
            CHECK(strstr(m3_txt, "wfd_audio_codecs: none\r\n") != NULL);
            CHECK(strstr(m3_txt, "AAC") == NULL);
        } else {
            /* Stage 2: omit wfd_car_display_mode + exact 64B CEA[5]=0x00000020 (1280x720p30) + audio none! */
            CHECK(strstr(m3_txt, "wfd_car_display_mode") == NULL);
            CHECK(strncmp(vf_val, "28 00 03 7F 00000020 00000000 00000000 00 0000 0000 00 none none", 64u) == 0);
            CHECK(strstr(m3_txt, "wfd_audio_codecs: none\r\n") != NULL);
            CHECK(strstr(m3_txt, "AAC") == NULL);
        }

        /* Drive M5 SETUP trigger -> M6 SETUP */
        const char *m5_b = "wfd_trigger_method: SETUP\r\n";
        char m5_q[256];
        snprintf(m5_q, sizeof(m5_q),
                 "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\n"
                 "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(m5_b), m5_b);
        phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5_q, strlen(m5_q));
        drain_car_poll(sess);
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M5 200 OK */
        CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)); /* M6 SETUP */

        iccoa_session_stats_t st;
        if (stage < 2) {
            /* Stage 0 & Stage 1: simulate M6 403 Forbidden -> verify rtsp_m6_403=true, rtsp_m6_ok=false */
            const char *m6_403 = "RTSP/1.0 403 Forbidden\r\nCSeq: 2\r\nServer: HeyCast/3.2\r\n\r\n";
            phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_403, strlen(m6_403));
            drain_car_poll(sess);
            iccoa_session_get_stats(sess, &st);
            CHECK(st.rtsp_m6_403 == true && st.rtsp_m6_ok == false && !st.rtsp_playing);
        } else {
            /* Stage 2: simulate M6 200 OK -> emits M7 PLAY -> verify rtsp_m6_ok=true, rtsp_m6_403=false */
            const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: 778899\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
            phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
            drain_car_poll(sess);
            CHECK(phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen));
            rbuf[rlen] = '\0';
            CHECK(strncmp((char *)rbuf, "PLAY ", 5) == 0 && strstr((char *)rbuf, "Session: 778899") != NULL);
            iccoa_session_get_stats(sess, &st);
            CHECK(st.rtsp_m6_ok == true && st.rtsp_m6_403 == false);
        }

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
    }

    iccoa_crypto_free(&car_crypto);
    iccoa_crypto_free(&phone_crypto);
}

/* ============================================================================
 * 14. Suite 10: v1.5 RTSP M13 wfd_idr_request + 800ms VIEW_RECT(0) Debounce +
 *               2 MiB USB RX Backpressure + 250ms 18D1:2D00 Transient Debounce
 * ============================================================================ */

static int extract_cseq_from_rtsp(const char *txt) {
    if (!txt) return -1;
    const char *p = strstr(txt, "CSeq:");
    if (!p) return -1;
    return atoi(p + 5);
}

static bool pop_next_m13_idr_req(mock_aoa_pipe_t *pipe, uint32_t ch_rtsp, int *out_cseq) {
    uint32_t rch = 0u;
    uint8_t rbuf[2048];
    size_t rlen = 0u;
    while (phone_recv_mux_frame(pipe, &rch, rbuf, sizeof(rbuf) - 1u, &rlen)) {
        if (rch != ch_rtsp) continue;
        rbuf[rlen] = '\0';
        const char *txt = (const char *)rbuf;
        if (strncmp(txt, "SET_PARAMETER rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\n", 59u) == 0 &&
            strstr(txt, "Content-Type: text/parameters\r\n") != NULL &&
            strstr(txt, "Content-Length: 17\r\n") != NULL &&
            strstr(txt, "\r\n\r\nwfd_idr_request\r\n") != NULL) {
            if (out_cseq) *out_cseq = extract_cseq_from_rtsp(txt);
            return true;
        }
    }
    return false;
}

static void test_suite_v15_idr_view_debounce_and_usb_stability(void) {
    /* ---- 10a & 10b: RTSP M13 wfd_idr_request + native59 800ms VIEW_RECT(0) debounce ---- */
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);

    iccoa_crypto_ctx_t car_crypto, phone_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);

    mock_aoa_pipe_t pipe;
    pipe_init(&pipe);

    iccoa_nvdec_config_t ncfg;
    memset(&ncfg, 0, sizeof(ncfg));
    ncfg.win_x = ICCOA_CENTER_WIN_X; ncfg.win_y = ICCOA_CENTER_WIN_Y;
    ncfg.win_w = ICCOA_CENTER_WIN_W; ncfg.win_h = ICCOA_CENTER_WIN_H;
    ncfg.target_fps = 30; ncfg.render_mode = ICCOA_RENDER_NATIVE59;
    iccoa_nvdec_t *nvdec = iccoa_nvdec_create(&ncfg);
    CHECK(nvdec != NULL);

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    iccoa_audio_t *audio = iccoa_audio_create(&acfg);
    CHECK(audio != NULL);

    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    iccoa_vehicle_t *vehicle = iccoa_vehicle_create(&vcfg);
    CHECK(vehicle != NULL);

    iccoa_session_config_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                  = &cfg;
    sopts.crypto               = &car_crypto;
    sopts.nvdec                = nvdec;
    sopts.audio                = audio;
    sopts.vehicle              = vehicle;
    sopts.disable_bridge_flags = true;
    sopts.view_grace_ms        = 40u;
    sopts.view_hide_debounce_ms = ICCOA_VIEW_HIDE_DEBOUNCE_MS;

    iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
    iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
    CHECK(sess != NULL);

    uint8_t session_key[16];
    uint32_t ch_ctrl = 0u;
    CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &phone_crypto,
                                  true, true, session_key, &ch_ctrl));

    /* Collect deferred RTSP channel ID */
    uint32_t ch_rtsp = 0u;
    uint32_t rch = 0u;
    uint8_t rbuf[2048];
    size_t rlen = 0u;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u) {
            iccoa_mux_create_sock_msg_t cm;
            if (iccoa_mux_unpack_create_sock(rbuf, &cm) == ICCOA_OK && cm.port == ICCOA_PORT_RTSP) {
                ch_rtsp = (uint32_t)cm.channel_id;
            }
        }
    }
    CHECK(ch_rtsp >= 2u);

    /* Drive RTSP M1 -> M7 PLAY so rtsp_playing==true and Session ID is bound */
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
    drain_car_poll(sess);
    acc_pq_clear(&pipe.car_to_phone);

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n\r\n";
    const char *m5_b  = "wfd_trigger_method: SETUP\r\n";
    char m5_q[256];
    snprintf(m5_q, sizeof(m5_q),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_b), m5_b);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5_q, strlen(m5_q));
    drain_car_poll(sess);
    acc_pq_clear(&pipe.car_to_phone);

    const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: 998877\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
    drain_car_poll(sess);
    acc_pq_clear(&pipe.car_to_phone);

    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 998877\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
    drain_car_poll(sess);
    acc_pq_clear(&pipe.car_to_phone);

    iccoa_session_stats_t st;
    iccoa_session_get_stats(sess, &st);
    CHECK(st.rtsp_playing == true);

    /* 10a-1: Direct M13 request + rate limit + 200 OK handling */
    CHECK(iccoa_session_request_idr(sess, "unit_direct") == ICCOA_OK);
    /* Immediate second call within <1000ms MUST be rate-limited */
    CHECK(iccoa_session_request_idr(sess, "unit_ratelimit") == ICCOA_ERR_AGAIN);
    int idr_cseq = -1;
    CHECK(pop_next_m13_idr_req(&pipe, ch_rtsp, &idr_cseq) && idr_cseq >= 4);

    char m13_ok[128];
    snprintf(m13_ok, sizeof(m13_ok), "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 998877\r\n\r\n", idr_cseq);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m13_ok, strlen(m13_ok));
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.idr_reqs_tx == 1u && st.idr_reqs_ok == 1u);

    /* 10a-2: Wireless CarPlay yield -> exit MUST immediately trigger M13 wfd_idr_request (zero 60s black screen!) */
    acc_pq_clear(&pipe.car_to_phone);
    iccoa_vehicle_set_carplay_active(vehicle, true);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.carplay_yielded == true);
    acc_pq_clear(&pipe.car_to_phone);

    iccoa_vehicle_set_carplay_active(vehicle, false);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms()) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.carplay_yielded == false);
    int cp_idr_cseq = -1;
    CHECK(pop_next_m13_idr_req(&pipe, ch_rtsp, &cp_idr_cseq) && cp_idr_cseq > idr_cseq);
    snprintf(m13_ok, sizeof(m13_ok), "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 998877\r\n\r\n", cp_idr_cseq);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m13_ok, strlen(m13_ok));
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.idr_reqs_tx == 2u && st.idr_reqs_ok == 2u);

    /* 10a-3: RTP video packet loss automatically triggers M13 wfd_idr_request after >=1000ms rate-limit */
    const uint32_t CH_RTP = 7u;
    phone_send_ch1_create(&pipe, ICCOA_PORT_RTP, (int32_t)CH_RTP,
                          ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
    drain_car_poll(sess);

    uint8_t pes_v[24];
    size_t pvl = 0u;
    pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x01; pes_v[pvl++] = 0xE0;
    pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x80; pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x00;
    pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x00; pes_v[pvl++] = 0x01;
    pes_v[pvl++] = 0x65; pes_v[pvl++] = 0x88; pes_v[pvl++] = 0x84;

    uint8_t ts_v[188], rtp_v[512];
    build_ts_packet(ts_v, ICCOA_TS_FALLBACK_VIDEO_PID, 1, 0, pes_v, pvl);
    size_t rtp_v_len = wrap_rtp_tcp(rtp_v, sizeof(rtp_v), 1u, 90000u, 1, ts_v, sizeof(ts_v));
    phone_send_mux_frame(&pipe, CH_RTP, rtp_v, rtp_v_len);
    drain_car_poll(sess);

    iccoa_sleep_ms(1050u); /* Clear 1000ms M13 rate-limit */
    acc_pq_clear(&pipe.car_to_phone);

    /* Skip RTP seq 2 -> deliver seq 3 */
    build_ts_packet(ts_v, ICCOA_TS_FALLBACK_VIDEO_PID, 0, 1, pes_v + 9, 4);
    rtp_v_len = wrap_rtp_tcp(rtp_v, sizeof(rtp_v), 3u, 90000u, 1, ts_v, sizeof(ts_v));
    phone_send_mux_frame(&pipe, CH_RTP, rtp_v, rtp_v_len);
    drain_car_poll(sess);
    int loss_idr_cseq = -1;
    CHECK(pop_next_m13_idr_req(&pipe, ch_rtsp, &loss_idr_cseq) && loss_idr_cseq > cp_idr_cseq);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.video_loss_events >= 1u && st.idr_reqs_tx == 3u);

    /* 10b: native59 transient VIEW_RECT(0) <800ms cancelled by VIEW_RECT(1) -> ZERO Background / focus storm! */
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
    acc_pq_clear(&pipe.car_to_phone);
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    uint64_t t_hide = iccoa_monotonic_ms();
    CHECK(iccoa_session_tick(sess, t_hide + 650u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground == true && st.view_occluded == false && st.view_hide_pending == true);

    /* Visible rect arrives at +700ms -> cancels debounce! */
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
    CHECK(iccoa_session_tick(sess, t_hide + 1200u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground == true && st.view_occluded == false && st.view_hide_pending == false);
    /* Verify ZERO Background packets were emitted during the 700ms glitch */
    uint8_t dec[1024];
    size_t dec_len = 0u;
    iccoa_ucar_header_t rhdr;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch == ch_ctrl &&
            iccoa_ucar_decrypt_message(session_key, rbuf, rlen, dec, sizeof(dec), &dec_len) == ICCOA_OK &&
            iccoa_ucar_unpack_header(dec, &rhdr) == ICCOA_OK) {
            CHECK(rhdr.method != ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND);
        }
    }

    iccoa_session_destroy(sess);
    pipe_free(&pipe);
    iccoa_vehicle_destroy(vehicle);
    iccoa_audio_destroy(audio);
    iccoa_nvdec_destroy(nvdec);
    iccoa_crypto_free(&car_crypto);
    iccoa_crypto_free(&phone_crypto);

    /* ---- 10c: 2 MiB USB rx_ring backpressure pause & resume with ZERO silent byte loss ---- */
    iccoa_usb_rx_ring_t ring;
    CHECK(iccoa_usb_rx_ring_init(&ring, ICCOA_USB_RX_RING_CAP, ICCOA_USB_RX_BACKPRESSURE_MIN_FREE) == ICCOA_OK);
    CHECK(ring.cap == 2u * 1024u * 1024u);
    CHECK(!iccoa_usb_rx_ring_should_pause(&ring));

    uint8_t urb_chunk[ICCOA_USB_RX_URB_SIZE];
    uint64_t total_pushed = 0u;
    uint32_t urb_seq = 0u;
    while (!iccoa_usb_rx_ring_should_pause(&ring)) {
        for (size_t i = 0; i < sizeof(urb_chunk); i++) {
            urb_chunk[i] = (uint8_t)(((total_pushed + i) * 13u + 7u) & 0xFFu);
        }
        bool ovf = false;
        CHECK(iccoa_usb_rx_ring_push(&ring, urb_chunk, sizeof(urb_chunk), &ovf) == sizeof(urb_chunk));
        CHECK(!ovf);
        total_pushed += sizeof(urb_chunk);
        urb_seq++;
        CHECK(urb_seq <= 200u);
    }
    /* Free space just dropped below 64 KiB, yet 3 other in-flight 16 KiB URBs (48 KiB) still fit with 0 overflow! */
    CHECK(iccoa_usb_rx_ring_free_space(&ring) < ICCOA_USB_RX_BACKPRESSURE_MIN_FREE);
    CHECK(iccoa_usb_rx_ring_free_space(&ring) >= 3u * ICCOA_USB_RX_URB_SIZE);
    for (int extra = 0; extra < 3; extra++) {
        for (size_t i = 0; i < sizeof(urb_chunk); i++) {
            urb_chunk[i] = (uint8_t)(((total_pushed + i) * 13u + 7u) & 0xFFu);
        }
        bool ovf = false;
        CHECK(iccoa_usb_rx_ring_push(&ring, urb_chunk, sizeof(urb_chunk), &ovf) == sizeof(urb_chunk));
        CHECK(!ovf);
        total_pushed += sizeof(urb_chunk);
    }
    /* Attempting to overfill beyond 2 MiB MUST NOT silently overwrite unread head bytes */
    bool ovf = false;
    CHECK(iccoa_usb_rx_ring_push(&ring, urb_chunk, sizeof(urb_chunk), &ovf) == 0u);
    CHECK(ovf == true && ring.overflows == 1u);

    /* Consumer drains 128 KiB -> backpressure releases & every byte matches exact sequence! */
    uint8_t out_chunk[ICCOA_USB_RX_URB_SIZE];
    uint64_t total_popped = 0u;
    for (int c = 0; c < 8; c++) {
        CHECK(iccoa_usb_rx_ring_pop(&ring, out_chunk, sizeof(out_chunk)) == sizeof(out_chunk));
        for (size_t i = 0; i < sizeof(out_chunk); i++) {
            uint8_t exp = (uint8_t)(((total_popped + i) * 13u + 7u) & 0xFFu);
            CHECK(out_chunk[i] == exp);
        }
        total_popped += sizeof(out_chunk);
    }
    CHECK(!iccoa_usb_rx_ring_should_pause(&ring));

    /* Push 4 more wrap-around URBs and verify 100% lossless byte stream across 2 MiB wrap boundary */
    for (int w = 0; w < 4; w++) {
        for (size_t i = 0; i < sizeof(urb_chunk); i++) {
            urb_chunk[i] = (uint8_t)(((total_pushed + i) * 13u + 7u) & 0xFFu);
        }
        ovf = false;
        CHECK(iccoa_usb_rx_ring_push(&ring, urb_chunk, sizeof(urb_chunk), &ovf) == sizeof(urb_chunk));
        CHECK(!ovf);
        total_pushed += sizeof(urb_chunk);
    }
    while (ring.used > 0u) {
        size_t got = iccoa_usb_rx_ring_pop(&ring, out_chunk, sizeof(out_chunk));
        CHECK(got > 0u);
        for (size_t i = 0; i < got; i++) {
            uint8_t exp = (uint8_t)(((total_popped + i) * 13u + 7u) & 0xFFu);
            CHECK(out_chunk[i] == exp);
        }
        total_popped += got;
    }
    CHECK(total_popped == total_pushed);
    iccoa_usb_rx_ring_free(&ring);

    /* ---- 10d: 250ms 18D1:2D00 transient glitch debounce (18D1:2D01 keeps 0ms immediate attach) ---- */
    CHECK(iccoa_aoa_2d00_debounce_needs_delay(0x18D1u, 0x2D00u) == true);
    CHECK(iccoa_aoa_2d00_debounce_needs_delay(0x18D1u, 0x2D01u) == false);
    CHECK(iccoa_aoa_2d00_debounce_needs_delay(0x18D1u, 0x2D04u) == false);
    CHECK(iccoa_aoa_2d00_debounce_needs_delay(0x18D1u, 0x2D05u) == false);

    iccoa_aoa_2d00_debounce_t db;
    iccoa_aoa_2d00_debounce_init(&db, ICCOA_AOA_2D00_DEBOUNCE_MS);

    iccoa_aoa_probe_dev_id_t dev_glitch;
    memset(&dev_glitch, 0, sizeof(dev_glitch));
    dev_glitch.path = 1u; dev_glitch.devno = 5u; dev_glitch.generation = 2u;
    dev_glitch.vendor = 0x18D1u; dev_glitch.device = 0x2D00u;

    /* Transient 150ms 2d00 glitch (ADB flip): removed before 250ms -> filtered, never attached! */
    iccoa_aoa_2d00_debounce_arm(&db, &dev_glitch, 1000ULL);
    iccoa_aoa_probe_dev_id_t ready;
    CHECK(!iccoa_aoa_2d00_debounce_pop_ready(&db, 1100ULL, &ready));
    CHECK(iccoa_aoa_2d00_debounce_on_remove(&db, 1u, 5u, 2u) == true);
    CHECK(db.dropped_count == 1u);
    CHECK(!iccoa_aoa_2d00_debounce_pop_ready(&db, 1300ULL, &ready));
    CHECK(db.accepted_count == 0u);

    /* Real stable 2d00: waits exactly 250ms then attaches cleanly */
    dev_glitch.devno = 6u; dev_glitch.generation = 3u;
    iccoa_aoa_2d00_debounce_arm(&db, &dev_glitch, 2000ULL);
    uint32_t wms = 0u;
    CHECK(iccoa_aoa_2d00_debounce_next_wait_ms(&db, 2249ULL, &wms) && wms == 1u);
    CHECK(!iccoa_aoa_2d00_debounce_pop_ready(&db, 2249ULL, &ready));
    CHECK(iccoa_aoa_2d00_debounce_pop_ready(&db, 2250ULL, &ready));
    CHECK(ready.devno == 6u && ready.generation == 3u && db.accepted_count == 1u);

    /* ---- 10e: Regression (#113-4) Plug-in during active cellular call -> hangup MUST restore focus_want=1 ---- */
    {
        iccoa_config_t cfg2;
        iccoa_config_init_defaults(&cfg2);
        iccoa_crypto_ctx_t cc2, pc2;
        CHECK(iccoa_crypto_init(&cc2, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc2, &cfg2) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc2, NULL) == ICCOA_OK);

        mock_aoa_pipe_t p2;
        pipe_init(&p2);
        iccoa_transport_t tr2 = { &g_mock_pipe_ops, &p2 };

        /* start_worker=1 mirrors real QNX boot state where initial focus_want==0! */
        iccoa_audio_config_t ac2;
        memset(&ac2, 0, sizeof(ac2));
        ac2.start_worker = 1;
        iccoa_audio_t *au2 = iccoa_audio_create(&ac2);
        CHECK(au2 != NULL);
        iccoa_audio_stats_t ast2;
        iccoa_audio_get_stats(au2, &ast2);
        CHECK(ast2.focus_want == 0);

        iccoa_session_options_t so2;
        memset(&so2, 0, sizeof(so2));
        so2.cfg                  = &cfg2;
        so2.crypto               = &cc2;
        so2.audio                = au2;
        so2.disable_bridge_flags = true;
        iccoa_session_t *s2 = iccoa_session_create(tr2, &so2);
        CHECK(s2 != NULL);

        uint8_t sk2[16];
        uint32_t ch_ctrl2 = 0u;
        CHECK(v14_do_auth_and_control(s2, &p2, &cfg2, &pc2, false, true, sk2, &ch_ctrl2));

        /* 1. Vehicle BT HFP (conn=104) & phone cellular call are ALREADY active before first video arrives */
        iccoa_vehicle_status_t vhfp;
        memset(&vhfp, 0, sizeof(vhfp));
        vhfp.effective_night = -1;
        vhfp.active_conn     = 104;
        vhfp.active_ent_conn = 0;
        iccoa_session_on_vehicle_status(s2, &vhfp);

        iccoa_pb_notify_phone_state_t pst;
        memset(&pst, 0, sizeof(pst));
        pst.cs = ICCOA_CALL_ACTIVE;
        pst.is_wechat_qq_call = false;
        uint8_t pb2[128];
        size_t pbl2 = 0u;
        CHECK(iccoa_pb_encode_notify_phone_state(&pst, pb2, sizeof(pb2), &pbl2) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&p2, &pc2, sk2, ch_ctrl2,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_PHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 501u, pb2, pbl2) == ICCOA_OK);
        drain_car_poll(s2);
        iccoa_audio_get_stats(au2, &ast2);
        CHECK(ast2.phone_call_active == 1 && ast2.focus_want == 0);

        /* 2. Video starts while BT HFP (104) is active -> video_claimed=true, focus_want stays 0 & deferred! */
        const uint32_t CH_RTP2 = 9u;
        phone_send_ch1_create(&p2, ICCOA_PORT_RTP, (int32_t)CH_RTP2,
                              ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(s2);
        uint8_t pes2[24];
        size_t pv2 = 0u;
        pes2[pv2++] = 0x00; pes2[pv2++] = 0x00; pes2[pv2++] = 0x01; pes2[pv2++] = 0xE0;
        pes2[pv2++] = 0x00; pes2[pv2++] = 0x00; pes2[pv2++] = 0x80; pes2[pv2++] = 0x00; pes2[pv2++] = 0x00;
        pes2[pv2++] = 0x00; pes2[pv2++] = 0x00; pes2[pv2++] = 0x00; pes2[pv2++] = 0x01;
        pes2[pv2++] = 0x65; pes2[pv2++] = 0x88; pes2[pv2++] = 0x84;
        uint8_t ts2[188], rtp2[512];
        build_ts_packet(ts2, ICCOA_TS_FALLBACK_VIDEO_PID, 1, 0, pes2, pv2);
        size_t rlen2 = wrap_rtp_tcp(rtp2, sizeof(rtp2), 1u, 90000u, 1, ts2, sizeof(ts2));
        phone_send_mux_frame(&p2, CH_RTP2, rtp2, rlen2);
        drain_car_poll(s2);
        iccoa_audio_get_stats(au2, &ast2);
        CHECK(ast2.phone_call_active == 1 && ast2.focus_want == 0);

        /* 3. Phone hangs up while vehicle HFP(104) is STILL active -> deferred (no premature collision with 104)! */
        pst.cs = ICCOA_CALL_IDLE;
        CHECK(iccoa_pb_encode_notify_phone_state(&pst, pb2, sizeof(pb2), &pbl2) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&p2, &pc2, sk2, ch_ctrl2,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_PHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 502u, pb2, pbl2) == ICCOA_OK);
        drain_car_poll(s2);
        iccoa_audio_get_stats(au2, &ast2);
        iccoa_session_stats_t sst2;
        iccoa_session_get_stats(s2, &sst2);
        CHECK(sst2.pending_post_call_reacquire == true && ast2.focus_want == 0);

        /* 3b. Vehicle HFP exits (activeConn -> 21) -> deferred reacquire runs & focus_want flips to 1! */
        vhfp.active_conn = 21;
        vhfp.active_ent_conn = 21;
        iccoa_session_on_vehicle_status(s2, &vhfp);
        iccoa_audio_get_stats(au2, &ast2);
        iccoa_session_get_stats(s2, &sst2);
        CHECK(sst2.pending_post_call_reacquire == false && ast2.phone_call_active == 0 && ast2.focus_want == 1);

        int16_t pcm_chk[240 * 2];
        for (int i = 0; i < 240 * 2; i++) pcm_chk[i] = 5000;
        CHECK(iccoa_audio_push_media_pcm(au2, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm_chk, 240u) == 240);
        iccoa_audio_get_stats(au2, &ast2);
        CHECK(ast2.music_buffered_frames == 240u);

        /* 4. Same verification for CallInfo(ACTIVE -> IDLE) path when focus_want was 0 (non-HFP vehicle) */
        iccoa_audio_focus_end(au2);
        iccoa_pb_call_info_t ci;
        memset(&ci, 0, sizeof(ci));
        ci.call_state = ICCOA_CALL_ACTIVE;
        ci.is_ip_call = false;
        CHECK(iccoa_pb_encode_call_info(&ci, pb2, sizeof(pb2), &pbl2) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&p2, &pc2, sk2, ch_ctrl2,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 503u, pb2, pbl2) == ICCOA_OK);
        drain_car_poll(s2);
        ci.call_state = ICCOA_CALL_IDLE;
        CHECK(iccoa_pb_encode_call_info(&ci, pb2, sizeof(pb2), &pbl2) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&p2, &pc2, sk2, ch_ctrl2,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 504u, pb2, pbl2) == ICCOA_OK);
        drain_car_poll(s2);
        iccoa_audio_get_stats(au2, &ast2);
        CHECK(ast2.phone_call_active == 0 && ast2.focus_want == 1);

        iccoa_session_destroy(s2);
        pipe_free(&p2);
        iccoa_audio_destroy(au2);
        iccoa_crypto_free(&cc2);
        iccoa_crypto_free(&pc2);
    }
}

/* ============================================================================
 * 15. Suite 11: v1.6 P0-3 PCM vs FAAD2 + P1 L1->L2 Silence Self-Healing Watchdog +
 *               P1-2 Zombie 18D1:2D00 2.5s Fast Recovery
 * ============================================================================ */

typedef struct {
    uint64_t now_ms;
} v16_mock_clock_t;

static uint64_t v16_mock_now_ms(void *user) {
    return ((v16_mock_clock_t *)user)->now_ms;
}

/* Pop and decrypt the next encrypted CONTROL (cat=1) packet sent by car to phone */
static bool v16_pop_next_ctrl_msg(mock_aoa_pipe_t *pipe,
                                  const uint8_t sk[16], uint32_t ch_ctrl,
                                  iccoa_ucar_header_t *out_hdr,
                                  uint8_t *out_body, size_t body_cap, size_t *out_body_len) {
    uint32_t rch = 0u;
    uint8_t rbuf[4096];
    size_t rlen = 0u;
    while (phone_recv_mux_frame(pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch != ch_ctrl) continue;
        /* Skip 20B unencrypted ACKs */
        if (rlen == ICCOA_UCAR_HEADER_SIZE) {
            iccoa_ucar_header_t ah;
            if (iccoa_ucar_unpack_header(rbuf, &ah) == ICCOA_OK && ah.category == ICCOA_CAT_ACK) {
                continue;
            }
        }
        uint8_t plain[4096];
        size_t plen = 0u;
        if (iccoa_ucar_decrypt_message(sk, rbuf, rlen, plain, sizeof(plain), &plen) != ICCOA_OK) {
            continue;
        }
        if (plen < ICCOA_UCAR_HEADER_SIZE) continue;
        if (iccoa_ucar_unpack_header(plain, out_hdr) != ICCOA_OK) {
            continue;
        }
        if (out_hdr->category != ICCOA_CAT_CONTROL) continue;
        const uint8_t *bptr = plain + ICCOA_UCAR_HEADER_SIZE;
        size_t blen = plen - ICCOA_UCAR_HEADER_SIZE;
        if (out_body && blen > 0u) {
            size_t cp = (blen < body_cap) ? blen : body_cap;
            memcpy(out_body, bptr, cp);
        }
        if (out_body_len) *out_body_len = blen;
        return true;
    }
    return false;
}

/* Drive AUTH + CONTROL + RTSP M1..M7 + RTP channel to reach rtsp_playing=true */
static void v16_drive_to_rtsp_playing(iccoa_session_t *sess, mock_aoa_pipe_t *pipe,
                                      const iccoa_config_t *cfg, iccoa_crypto_ctx_t *pc,
                                      uint8_t out_sk[16], uint32_t *out_ch_ctrl,
                                      uint32_t *out_ch_rtsp, uint32_t *out_ch_rtp) {
    CHECK(v14_do_auth_and_control(sess, pipe, cfg, pc, true, true, out_sk, out_ch_ctrl));
    uint32_t ch_rtsp = 13u;
    uint32_t ch_uibc = 14u;
    uint32_t ch_rtp  = 15u;
    phone_send_ch1_create(pipe, ICCOA_PORT_RTSP, (int32_t)ch_rtsp,
                          ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
    phone_send_ch1_create(pipe, ICCOA_PORT_UIBC, (int32_t)ch_uibc,
                          ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0\r\n\r\n";
    const char *m3_b  = "wfd_video_formats\r\nwfd_audio_codecs\r\n";
    char m3_q[256];
    snprintf(m3_q, sizeof(m3_q),
             "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m3_b), m3_b);
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m3_q, strlen(m3_q));
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    const char *m5_b = "wfd_trigger_method: SETUP\r\n";
    char m5_q[256];
    snprintf(m5_q, sizeof(m5_q),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_b), m5_b);
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m5_q, strlen(m5_q));
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    phone_send_ch1_create(pipe, ICCOA_PORT_RTP, (int32_t)ch_rtp,
                          ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
    const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: 616161\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 616161\r\n\r\n";
    phone_send_mux_frame(pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
    drain_car_poll(sess);
    acc_pq_clear(&pipe->car_to_phone);

    iccoa_session_stats_t st;
    iccoa_session_get_stats(sess, &st);
    CHECK(st.rtsp_playing == true);
    if (out_ch_rtsp) *out_ch_rtsp = ch_rtsp;
    if (out_ch_rtp)  *out_ch_rtp  = ch_rtp;
}

static void v16_send_music_playing(mock_aoa_pipe_t *pipe, iccoa_crypto_ctx_t *pc,
                                   const uint8_t sk[16], uint32_t ch_ctrl,
                                   uint32_t seq, bool is_playing) {
    iccoa_pb_notify_music_info_t mi;
    memset(&mi, 0, sizeof(mi));
    snprintf(mi.title, sizeof(mi.title), "TestTrack");
    snprintf(mi.artist_name, sizeof(mi.artist_name), "TestArtist");
    mi.is_playing = is_playing;
    uint8_t pb[256];
    size_t pbl = 0u;
    CHECK(iccoa_pb_encode_notify_music_info(&mi, pb, sizeof(pb), &pbl) == ICCOA_OK);
    CHECK(phone_send_ucar_enc(pipe, pc, sk, ch_ctrl,
                              ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MUSIC_INFO,
                              ICCOA_FMT_PB3, ICCOA_MSG_SEND, seq, pb, pbl) == ICCOA_OK);
}

static void v16_feed_wfd_adts_via_rtp(iccoa_session_t *sess, mock_aoa_pipe_t *pipe,
                                      uint32_t ch_rtp, uint16_t *rtp_seq, uint8_t *cc,
                                      const uint8_t *adts, size_t adts_len) {
    uint8_t pes[128];
    CHECK(9u + adts_len <= sizeof(pes));
    pes[0] = 0x00u; pes[1] = 0x00u; pes[2] = 0x01u; pes[3] = 0xC0u; /* Audio stream */
    uint16_t pes_len = (uint16_t)(3u + adts_len);
    pes[4] = (uint8_t)(pes_len >> 8);
    pes[5] = (uint8_t)(pes_len & 0xFFu);
    pes[6] = 0x80u; pes[7] = 0x00u; pes[8] = 0x00u;
    memcpy(pes + 9u, adts, adts_len);
    uint8_t ts[188], rtp[512];
    build_ts_packet(ts, ICCOA_TS_FALLBACK_AUDIO_PID, 1, (*cc)++ & 0x0Fu, pes, 9u + adts_len);
    size_t rlen = wrap_rtp_tcp(rtp, sizeof(rtp), (*rtp_seq)++, 90000u, 1, ts, sizeof(ts));
    phone_send_mux_frame(pipe, ch_rtp, rtp, rlen);
    drain_car_poll(sess);
}

static void test_suite_v16_pcm_faad2_silence_watchdog_and_zombie_reset(void) {
    /* ---- 11a: P0-3 Tightened ADTS validator + configured mime='audio/pcm' NEVER sent to FAAD2 ---- */
    {
        uint8_t adts_valid[64];
        size_t alen = build_adts_aac_48k_stereo(adts_valid, sizeof(adts_valid), 176, 0x10u, 0);
        CHECK(alen >= 7u);
        CHECK(iccoa_session_payload_looks_like_adts(adts_valid, alen) == true);

        /* Two concatenated valid ADTS frames -> accepted */
        uint8_t adts_two[128];
        memcpy(adts_two, adts_valid, alen);
        memcpy(adts_two + alen, adts_valid, alen);
        CHECK(iccoa_session_payload_looks_like_adts(adts_two, alen * 2u) == true);

        /* Garbage trailing bytes after a valid header -> rejected */
        uint8_t adts_garb[128];
        memcpy(adts_garb, adts_valid, alen);
        memset(adts_garb + alen, 0x33, 20u);
        CHECK(iccoa_session_payload_looks_like_adts(adts_garb, alen + 20u) == false);

        /* Bad layer (!=00), bad sf_idx (15), bad ch_cfg (0 and 7), and truncated frame -> all rejected */
        uint8_t bad[64];
        memcpy(bad, adts_valid, alen); bad[1] |= 0x02u; /* layer=01 */
        CHECK(iccoa_session_payload_looks_like_adts(bad, alen) == false);
        memcpy(bad, adts_valid, alen); bad[2] = (uint8_t)((1u << 6) | (15u << 2)); /* sf_idx=15 */
        CHECK(iccoa_session_payload_looks_like_adts(bad, alen) == false);
        memcpy(bad, adts_valid, alen); bad[2] &= 0xFEu; bad[3] &= 0x3Fu; /* ch_cfg=0 */
        CHECK(iccoa_session_payload_looks_like_adts(bad, alen) == false);
        memcpy(bad, adts_valid, alen); bad[2] |= 0x01u; bad[3] |= 0xC0u; /* ch_cfg=7 */
        CHECK(iccoa_session_payload_looks_like_adts(bad, alen) == false);
        CHECK(iccoa_session_payload_looks_like_adts(adts_valid, alen - 1u) == false);

        /* Full E2E MEDIA 57229: mime='audio/pcm' with 0xFF 0xF9 AND valid ADTS bytes MUST bypass FAAD2! */
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        iccoa_crypto_ctx_t cc, pc;
        CHECK(iccoa_crypto_init(&cc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

        iccoa_audio_config_t acfg;
        memset(&acfg, 0, sizeof(acfg));
        acfg.start_worker = 0;
        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_focus_begin(au);

        iccoa_session_options_t so;
        memset(&so, 0, sizeof(so));
        so.cfg = &cfg; so.crypto = &cc; so.audio = au; so.disable_bridge_flags = true;
        iccoa_session_t *sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);

        uint8_t sk[16];
        uint32_t ch_ctrl = 0u;
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &pc, false, true, sk, &ch_ctrl));

        const uint32_t CH_MEDIA = 19u;
        phone_send_ch1_create(&pipe, ICCOA_PORT_MEDIA, (int32_t)CH_MEDIA,
                              ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);

        /* Configure stream type=TTS(6) as raw PCM mime='audio/pcm' */
        iccoa_pb_notify_audio_player_state_t aps;
        memset(&aps, 0, sizeof(aps));
        aps.type            = ICCOA_AUDIO_TTS;
        aps.state           = ICCOA_AUDIO_STATE_START;
        aps.sample_rate     = 48000;
        aps.channel_mask    = ICCOA_CH_STEREO;
        aps.encoding_format = ICCOA_ENC_PCM_16BIT;
        aps.has_mime_type   = true;
        snprintf(aps.mime_type, sizeof(aps.mime_type), "audio/pcm");
        uint8_t pb[128];
        size_t pbl = 0u;
        CHECK(iccoa_pb_encode_notify_audio_player_state(&aps, pb, sizeof(pb), &pbl) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 601u, pb, pbl) == ICCOA_OK);
        drain_car_poll(sess);

        /* Packet 1: raw PCM starting with 0xFF 0xF9 0x4C 0x80 ... (looks like ADTS syncword!) */
        uint8_t fake_pcm[960];
        memset(fake_pcm, 0x10, sizeof(fake_pcm));
        fake_pcm[0] = 0xFFu; fake_pcm[1] = 0xF9u; fake_pcm[2] = 0x4Cu; fake_pcm[3] = 0x80u;
        fake_pcm[4] = 0x04u; fake_pcm[5] = 0x1Fu; fake_pcm[6] = 0xFCu;
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, CH_MEDIA,
                                  ICCOA_CAT_AUDIO, ICCOA_AUDIO_TTS,
                                  ICCOA_FMT_RAW, ICCOA_MSG_SEND, 602u,
                                  fake_pcm, sizeof(fake_pcm)) == ICCOA_OK);

        /* Packet 2: raw PCM whose bytes are literally a 100% valid ADTS frame! */
        uint8_t exact_adts_as_pcm[64];
        memset(exact_adts_as_pcm, 0, sizeof(exact_adts_as_pcm));
        memcpy(exact_adts_as_pcm, adts_valid, alen);
        size_t even_len = (alen + 3u) & ~3u; /* 4-byte stereo frame aligned */
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, CH_MEDIA,
                                  ICCOA_CAT_AUDIO, ICCOA_AUDIO_TTS,
                                  ICCOA_FMT_RAW, ICCOA_MSG_SEND, 603u,
                                  exact_adts_as_pcm, even_len) == ICCOA_OK);
        drain_car_poll(sess);

        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.aac_decode_errors == 0u);
        CHECK(ast.aac_frames_decoded == 0u);
        CHECK(ast.overlay_frames_in == (sizeof(fake_pcm) / 4u) + (even_len / 4u));

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_audio_destroy(au);
        iccoa_crypto_free(&cc);
        iccoa_crypto_free(&pc);
    }

    /* ---- 11b: P1 L1->L2 Post-Camera Silence Self-Healing Watchdog (full state machine + guardrails) ---- */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        iccoa_crypto_ctx_t cc, pc;
        CHECK(iccoa_crypto_init(&cc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);

        v16_mock_clock_t clk = { 10000ULL };
        iccoa_audio_focus_hooks_t fhooks = { NULL, v16_mock_now_ms, NULL, &clk };

        iccoa_audio_config_t acfg;
        memset(&acfg, 0, sizeof(acfg));
        acfg.start_worker = 0;
        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &fhooks);
        iccoa_audio_focus_begin(au);
        iccoa_audio_set_test_focus_state(au, 1 /* focus_held */, 0 /* muted */);

        /* Build a valid 48kHz stereo ADTS AAC frame that decodes to all-zero PCM (peak==0, global_gain=0)
         * and a loud ADTS AAC frame (peak>0, global_gain=176); code5=0x10u is an exact 5-bit hcb1 codeword */
        uint8_t adts_zero[64], adts_loud[64];
        size_t alen_zero = build_adts_aac_48k_stereo(adts_zero, sizeof(adts_zero), 0u, 0x10u, 0);
        size_t alen_loud = build_adts_aac_48k_stereo(adts_loud, sizeof(adts_loud), 176u, 0x10u, 0);
        CHECK(alen_zero >= 7u && alen_loud >= 7u);

        const char *no_wd_flag = "build/host/test_no_audio_wd.flag";
        (void)remove(no_wd_flag);

        /* Session 1: L1 triggers at 4.5s & recovers on peak>0; then L1->L2 triggers DISCONNECT(23) + soft reset */
        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
        iccoa_session_options_t so;
        memset(&so, 0, sizeof(so));
        so.cfg = &cfg; so.crypto = &cc; so.audio = au;
        so.disable_bridge_flags = true;
        so.usb_idle_timeout_ms  = 600000u; /* disable USB idle timeout for virtual clock jumps */
        so.flag_no_audio_watchdog_path = no_wd_flag;
        iccoa_session_t *sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);

        uint8_t sk[16];
        uint32_t ch_ctrl = 0u, ch_rtsp = 0u, ch_rtp = 0u;
        v16_drive_to_rtsp_playing(sess, &pipe, &cfg, &pc, sk, &ch_ctrl, &ch_rtsp, &ch_rtp);

        uint16_t rtp_seq = 1u;
        uint8_t ts_cc = 0u;
        uint32_t cseq = 700u;
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, true);
        drain_car_poll(sess);
        acc_pq_clear(&pipe.car_to_phone);

        /* Sub-test 1: Feed all-zero ADTS across 0..4400ms -> NO trigger yet
         * (frame #1 runs NeAACDecInit returning 0, frame #2 decodes 1024 zero stereo frames;
         * first RTP packet triggers sess_ensure_video_active() -> re-assert mock focus_held=1) */
        clk.now_ms = 10000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);

        iccoa_audio_silence_telemetry_t tel;
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.recent_peak == 0 && tel.music_aac_rx_count >= 1u);

        clk.now_ms = 14400ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 0u && st.custom_keys_tx == 0u);

        /* At t=14500ms (4.5s): L1 step 1 sends MEDIA_PAUSE(127) DOWN+UP */
        clk.now_ms = 14500ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);

        int pause_down = 0, pause_up = 0;
        iccoa_ucar_header_t uh;
        uint8_t ubody[256];
        size_t ulen = 0u;
        while (v16_pop_next_ctrl_msg(&pipe, sk, ch_ctrl, &uh, ubody, sizeof(ubody), &ulen)) {
            if (uh.method == ICCOA_CTRL_CUSTOM_KEY_EVENT) {
                iccoa_pb_custom_key_event_t ke;
                CHECK(iccoa_pb_decode_custom_key_event(ubody, ulen, &ke) == ICCOA_OK);
                CHECK(ke.keycode == ICCOA_KEYCODE_MEDIA_PAUSE);
                if (ke.action == 0) pause_down++;
                if (ke.action == 1) pause_up++;
            }
        }
        CHECK(pause_down == 1 && pause_up == 1);

        /* Phone briefly emits playing=0 during the 250ms gap -> MUST NOT abort MEDIA_PLAY(126)! */
        clk.now_ms = 14600ULL;
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, false);
        drain_car_poll(sess);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 14740ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 0u);

        /* At t=14750ms (+250ms): L1 step 2 sends MEDIA_PLAY(126) DOWN+UP */
        clk.now_ms = 14750ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        int play_down = 0, play_up = 0;
        while (v16_pop_next_ctrl_msg(&pipe, sk, ch_ctrl, &uh, ubody, sizeof(ubody), &ulen)) {
            if (uh.method == ICCOA_CTRL_CUSTOM_KEY_EVENT) {
                iccoa_pb_custom_key_event_t ke;
                CHECK(iccoa_pb_decode_custom_key_event(ubody, ulen, &ke) == ICCOA_OK);
                CHECK(ke.keycode == ICCOA_KEYCODE_MEDIA_PLAY);
                if (ke.action == 0) play_down++;
                if (ke.action == 1) play_up++;
            }
        }
        CHECK(play_down == 1 && play_up == 1);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 1u && st.audio_wd_l2_triggers == 0u);

        /* Phone resumes playing=1 and delivers audible non-zero audio -> L1 recovers, NO L2! */
        clk.now_ms = 15000ULL;
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, true);
        drain_car_poll(sess);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_loud, alen_loud);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_loud, alen_loud);
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.recent_peak > 0 && tel.music_non_zero_frames > 0u);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 20000ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l2_triggers == 0u && iccoa_session_is_alive(sess));

        /* Sub-test 2: Escape hatch /tmp/iccoa_no_audio_watchdog + precondition gates block triggers */
        FILE *ef = fopen(no_wd_flag, "wb");
        CHECK(ef != NULL);
        fputs("1\n", ef);
        fclose(ef);

        clk.now_ms = 21000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 28000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 1u && st.audio_wd_l2_triggers == 0u);
        (void)remove(no_wd_flag);

        /* Muted=1 gate MUST block L1 */
        iccoa_audio_set_test_focus_state(au, 1, 1 /* user_muted */);
        clk.now_ms = 28500ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 35000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 1u);
        iccoa_audio_set_test_focus_state(au, 1, 0 /* unmuted */);

        /* Sub-test 3: L1 fails -> after +3500ms persistent peak==0 && playing==1 -> L2 DISCONNECT(23) + 50ms flush + soft reset! */
        acc_pq_clear(&pipe.car_to_phone);
        clk.now_ms = 40000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 44500ULL; /* L1 PAUSE */
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 44750ULL; /* L1 PLAY */
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        acc_pq_clear(&pipe.car_to_phone);

        clk.now_ms = 48200ULL; /* +3450ms: NOT yet L2 */
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l2_triggers == 0u && iccoa_session_is_alive(sess));

        clk.now_ms = 48250ULL; /* +3500ms: L2 triggers CONTROL DISCONNECT(23)! */
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        int disc_found = 0;
        while (v16_pop_next_ctrl_msg(&pipe, sk, ch_ctrl, &uh, ubody, sizeof(ubody), &ulen)) {
            if (uh.method == ICCOA_CTRL_DISCONNECT && uh.msg_type == ICCOA_MSG_SEND_SYNC && ulen == 0u) {
                disc_found++;
            }
        }
        CHECK(disc_found == 1);
        iccoa_session_get_stats(sess, &st);
        /* #128/#129 regression: need_usb_soft_reset MUST be armed IMMEDIATELY on L2 DISCONNECT(23)! */
        CHECK(st.audio_wd_l2_triggers == 1u && iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);

        /* #128/#129 S26U race regression: S26U LY6/e->b() replies NotifyMirrorState(STOP_MIRROR=0)
         * within ~2-10ms of DISCONNECT(23). Car MUST ACK it, preserve the remaining 50ms flush window
         * (NOT prematurely close alive=false), and keep need_usb_soft_reset=true! */
        clk.now_ms = 48260ULL; /* +10ms */
        acc_pq_clear(&pipe.car_to_phone);
        iccoa_pb_notify_mirror_state_t stop_ms;
        memset(&stop_ms, 0, sizeof(stop_ms));
        stop_ms.mirror_state = ICCOA_MIRROR_STOP;
        uint8_t stop_pb[32];
        size_t stop_pbl = 0u;
        CHECK(iccoa_pb_encode_notify_mirror_state(&stop_ms, stop_pb, sizeof(stop_pb), &stop_pbl) == ICCOA_OK);
        uint32_t stop_seq = cseq++;
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MIRROR_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, stop_seq,
                                  stop_pb, stop_pbl) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, stop_seq));
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);

        /* Also verify peer CONTROL DISCONNECT(23) arriving at +15ms preserves the 50ms flush window */
        clk.now_ms = 48265ULL;
        uint32_t peer_disc_seq = cseq++;
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_DISCONNECT,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, peer_disc_seq,
                                  NULL, 0u) == ICCOA_OK);
        drain_car_poll(sess);
        CHECK(phone_expect_ack(&pipe, ch_ctrl, peer_disc_seq));
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);

        /* Still flushing at +40ms */
        clk.now_ms = 48290ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);

        /* +50ms TX flush done -> closes session & preserves need_usb_soft_reset=true! */
        clk.now_ms = 48300ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(!iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.wd_l2_consecutive == 1u && tel.wd_last_l2_ms == 48250ULL);
        iccoa_session_destroy(sess);
        pipe_free(&pipe);

        /* Sub-test 4: Session 2 reusing same audio -> <60s cooldown defers L2, >=60s triggers L2 #2 */
        pipe_init(&pipe);
        iccoa_audio_focus_begin(au);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);
        v16_drive_to_rtsp_playing(sess, &pipe, &cfg, &pc, sk, &ch_ctrl, &ch_rtsp, &ch_rtp);
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, true);
        drain_car_poll(sess);
        acc_pq_clear(&pipe.car_to_phone);

        clk.now_ms = 60000ULL; /* only 11.75s after L2 #1 -> within 60s cooldown */
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 64500ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 64750ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 68250ULL; /* still < 48250 + 60000 = 108250 -> L2 deferred! */
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 1u && st.audio_wd_l2_triggers == 0u && iccoa_session_is_alive(sess));

        /* Advance past 60s cooldown (t=109000) -> L1 -> L2 #2 fires! */
        clk.now_ms = 109000ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK); /* exits COOLDOWN -> IDLE */
        clk.now_ms = 109100ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 113600ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 113850ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 117350ULL;
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        /* Even if USB transport drops abruptly at +10ms inside L2 flush, need_usb_soft_reset MUST remain true! */
        pipe.connected = false;
        CHECK(iccoa_session_poll_once(sess, 0u) < 0);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l2_triggers == 1u && !iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.wd_l2_consecutive == 2u);
        iccoa_session_destroy(sess);
        pipe_free(&pipe);

        /* Sub-test 5: Session 3 (anti-loop cap 2/2) + peak>0 clears failure count + Condition B (0->1 stall) */
        pipe_init(&pipe);
        iccoa_audio_focus_begin(au);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);
        v16_drive_to_rtsp_playing(sess, &pipe, &cfg, &pc, sk, &ch_ctrl, &ch_rtsp, &ch_rtp);
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, true);
        drain_car_poll(sess);
        acc_pq_clear(&pipe.car_to_phone);

        clk.now_ms = 200000ULL; /* well past 60s cooldown, but wd_l2_consecutive==2 -> MUST stay quiet! */
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 210000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_zero, alen_zero);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 0u && st.audio_wd_l2_triggers == 0u && iccoa_session_is_alive(sess));

        /* Audible music returns -> immediately clears wd_l2_consecutive back to 0! */
        clk.now_ms = 211000ULL;
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_loud, alen_loud);
        v16_feed_wfd_adts_via_rtp(sess, &pipe, ch_rtp, &rtp_seq, &ts_cc, adts_loud, alen_loud);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.wd_l2_consecutive == 0u);

        /* Condition B: playing 1 -> 0 -> 1 with completely stalled music_in (0 new audio packets) triggers L1! */
        clk.now_ms = 212000ULL;
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, false);
        drain_car_poll(sess);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 213000ULL;
        v16_send_music_playing(&pipe, &pc, sk, ch_ctrl, cseq++, true);
        drain_car_poll(sess);
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK); /* starts silence timer */
        clk.now_ms = 217500ULL; /* +4500ms with 0 new audio packets -> L1 PAUSE */
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        clk.now_ms = 217750ULL; /* +250ms -> L1 PLAY */
        CHECK(iccoa_session_tick(sess, clk.now_ms) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(st.audio_wd_l1_triggers == 1u);

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_audio_destroy(au);
        iccoa_crypto_free(&cc);
        iccoa_crypto_free(&pc);
    }

    /* ---- 11c: P1-2 Zombie 18D1:2D00 2.5s Fast Recovery on Unmapped Channel with 0 Ch1 Frames ---- */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        iccoa_crypto_ctx_t cc;
        CHECK(iccoa_crypto_init(&cc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
        iccoa_session_options_t so;
        memset(&so, 0, sizeof(so));
        so.cfg = &cfg; so.crypto = &cc;
        so.disable_bridge_flags = true;
        so.usb_idle_timeout_ms  = 12000u; /* normal 12s watchdog; zombie MUST fire at 2.5s! */
        iccoa_session_t *sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);

        /* Residual unmapped dynamic channel ch=4 packets arrive with ZERO Ch1 frames */
        const uint8_t junk[16] = { 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
        phone_send_mux_frame(&pipe, 4u, junk, sizeof(junk));
        drain_car_poll(sess);

        uint64_t t0 = iccoa_mux_get_last_rx_ms(iccoa_session_get_mux(sess));
        iccoa_session_stats_t st;
        CHECK(iccoa_session_tick(sess, t0 + 2400ULL) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(iccoa_session_is_alive(sess) && !st.need_usb_soft_reset && st.mux.unmapped_channel_drops == 1u);

        /* At t0 + 2500ms: MUST return ICCOA_ERR_PROTO, close session & request USB soft reset! */
        CHECK(iccoa_session_tick(sess, t0 + 2500ULL) == ICCOA_ERR_PROTO);
        iccoa_session_get_stats(sess, &st);
        CHECK(!iccoa_session_is_alive(sess) && st.need_usb_soft_reset == true);
        iccoa_session_destroy(sess);
        pipe_free(&pipe);

        /* Negative control: unmapped ch=4 followed by valid Ch1 frame before 2.5s MUST NOT zombie-reset! */
        pipe_init(&pipe);
        sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);
        phone_send_mux_frame(&pipe, 4u, junk, sizeof(junk));
        drain_car_poll(sess);
        uint64_t t1 = iccoa_mux_get_last_rx_ms(iccoa_session_get_mux(sess));
        CHECK(iccoa_session_tick(sess, t1 + 1000ULL) == ICCOA_OK);
        phone_send_ch1_create(&pipe, ICCOA_PORT_AUTH, 12,
                              ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);
        CHECK(iccoa_session_tick(sess, t1 + 3500ULL) == ICCOA_OK);
        iccoa_session_get_stats(sess, &st);
        CHECK(iccoa_session_is_alive(sess) && !st.need_usb_soft_reset && st.mux.ch1_msgs_rx >= 1u);
        iccoa_session_destroy(sess);
        pipe_free(&pipe);

        iccoa_crypto_free(&cc);
    }
}

/* ============================================================================
 * 16. Suite 12: v1.8.0 E2E Mode A USB Full-Duplex Call, Call 4 Hangup Dedup
 *               & HFP Deferral, Live MUTE_USER Watchdog Unblock, USB_UNPLUGGED
 * ============================================================================ */

static int v18_unplug_read_bulk(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    (void)impl; (void)buf; (void)max_len; (void)timeout_ms;
    return ICCOA_ERR_USB_UNPLUGGED;
}

static int v18_unplug_write_bulk(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    (void)impl; (void)data; (void)len; (void)timeout_ms;
    return ICCOA_ERR_USB_UNPLUGGED;
}

static const iccoa_transport_ops_t g_v18_unplug_ops = {
    v18_unplug_read_bulk,
    v18_unplug_write_bulk,
    NULL, NULL, NULL
};

typedef struct {
    uint64_t now_ms;
    int      probe_6035;
    int      rel_6035;
    int      any_6030;
} v18_e2e_tel_mock_t;

static uint64_t v18_e2e_tel_now_ms(void *u) {
    return ((v18_e2e_tel_mock_t *)u)->now_ms;
}

static void v18_e2e_tel_sleep_ms(void *u, uint32_t ms) {
    ((v18_e2e_tel_mock_t *)u)->now_ms += (uint64_t)ms;
}

static int v18_e2e_tel_http_get(void *u, int port, const char *path,
                                char *out_body, size_t body_cap, int timeout_ms) {
    (void)timeout_ms;
    v18_e2e_tel_mock_t *m = (v18_e2e_tel_mock_t *)u;
    if (port == ICCOA_AUDIO_FOCUS_PORT_PRIMARY) {
        m->any_6030++;
        return -1;
    }
    if (port != ICCOA_AUDIO_FOCUS_PORT_FALLBACK) return -1;
    if (strstr(path, "/audio/focus?conn=168") != NULL) {
        m->probe_6035++;
        snprintf(out_body, body_cap,
                 "OK: conn=168 ev=fadedIn(168) err=0 confirmed=true active=168 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/release?conn=168") != NULL) {
        m->rel_6035++;
        snprintf(out_body, body_cap, "OK: released=168 active=104 ent=167");
        return 200;
    }
    return -1;
}

static void test_suite_v18_call_routing_mute_sync_and_usb_unplug(void) {
    /* ---- 12a: E2E Mode A S26U 10086 USB full-duplex call (MEDIA 57229 type=2 + 3x MIC start) ---- */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        iccoa_crypto_ctx_t cc, pc;
        CHECK(iccoa_crypto_init(&cc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&pc, &cfg) == ICCOA_OK);

        iccoa_audio_config_t acfg;
        memset(&acfg, 0, sizeof(acfg));
        acfg.start_worker = 0;
        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
        iccoa_session_options_t so;
        memset(&so, 0, sizeof(so));
        so.cfg = &cfg; so.crypto = &cc; so.audio = au;
        so.disable_bridge_flags = true;
        iccoa_session_t *sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);

        uint8_t sk[16];
        uint32_t ch_ctrl = 0u;
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &pc, false, true, sk, &ch_ctrl));

        /* Open MEDIA(57229) dynamic channel */
        const uint32_t CH_MEDIA = 10u;
        phone_send_ch1_create(&pipe, ICCOA_PORT_MEDIA, (int32_t)CH_MEDIA,
                              ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);

        /* Vehicle is on MPL8/167 (NO Bluetooth HFP) */
        iccoa_vehicle_status_t vst;
        memset(&vst, 0, sizeof(vst));
        vst.effective_night = -1;
        vst.active_conn = 167;
        vst.active_ent_conn = 167;
        iccoa_audio_set_test_focus_state(au, 1, 0);
        iccoa_session_on_vehicle_status(sess, &vst);

        uint8_t pb[256];
        size_t pbl = 0u;
        /* S26U sends CallInfo(ip_call=0, ACTIVE) + 3x NotifyMicrophoneState(state=1, 16000, MONO) */
        iccoa_pb_call_info_t ci;
        memset(&ci, 0, sizeof(ci));
        ci.call_state = ICCOA_CALL_ACTIVE;
        ci.is_ip_call = false;
        snprintf(ci.name, sizeof(ci.name), "10086");
        CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 601u, pb, pbl) == ICCOA_OK);

        iccoa_pb_notify_mic_state_t mst = { true, 16000, ICCOA_CH_MONO, ICCOA_ENC_PCM_16BIT };
        CHECK(iccoa_pb_encode_notify_mic_state(&mst, pb, sizeof(pb), &pbl) == ICCOA_OK);
        for (uint32_t k = 0; k < 3u; k++) {
            CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                      ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_MICROPHONE_STATE,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND, 602u + k, pb, pbl) == ICCOA_OK);
        }

        iccoa_pb_notify_audio_player_state_t apst;
        memset(&apst, 0, sizeof(apst));
        apst.type = ICCOA_AUDIO_STREAM_MODEM_CALL;
        apst.state = ICCOA_AUDIO_STATE_START;
        apst.sample_rate = 16000;
        apst.channel_mask = ICCOA_CH_STEREO;
        apst.has_mime_type = true;
        snprintf(apst.mime_type, sizeof(apst.mime_type), "audio/pcm");
        CHECK(iccoa_pb_encode_notify_audio_player_state(&apst, pb, sizeof(pb), &pbl) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 605u, pb, pbl) == ICCOA_OK);
        drain_car_poll(sess);

        /* Push S26U raw 16kHz 2ch S16_LE MODEM_CALL PCM over encrypted MEDIA(57229) */
        uint8_t call_pcm_le[160 * 2 * 2];
        for (size_t i = 0; i < 160u * 2u; i++) {
            iccoa_wr_le16(call_pcm_le + i * 2u, (uint16_t)6400);
        }
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, CH_MEDIA,
                                  ICCOA_CAT_AUDIO, ICCOA_AUDIO_STREAM_MODEM_CALL,
                                  ICCOA_FMT_RAW, ICCOA_MSG_SEND, 606u,
                                  call_pcm_le, sizeof(call_pcm_le)) == ICCOA_OK);
        drain_car_poll(sess);

        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.mic_active == 1 && ast.mic_starts == 1u && ast.mic_reuses == 2u);
        CHECK(ast.phone_call_active == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_USB_DUPLEX);
        CHECK(ast.overlay_buffered_frames >= 478u);

        int16_t mix[480 * 2];
        CHECK(iccoa_audio_mixer_pull(au, mix, 480u) == 480u);
        int exp = (6400 * ICCOA_AUDIO_GAIN_CALL_OV_Q8) >> 8; /* 5100 */
        CHECK(mix[100] >= exp - 4 && mix[100] <= exp + 4);

        /* ---- 12b: Call 4 double-hangup dedup (CallInfo IDLE + NotifyPhoneState IDLE) under HFP 104 ---- */
        vst.active_conn = 104;
        vst.active_ent_conn = 167;
        iccoa_session_on_vehicle_status(sess, &vst);
        /* Activate video_claimed so hangup path is live */
        const uint32_t CH_RTP = 11u;
        phone_send_ch1_create(&pipe, ICCOA_PORT_RTP, (int32_t)CH_RTP,
                              ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
        drain_car_poll(sess);
        uint8_t pes[24];
        size_t pv = 0u;
        pes[pv++] = 0x00; pes[pv++] = 0x00; pes[pv++] = 0x01; pes[pv++] = 0xE0;
        pes[pv++] = 0x00; pes[pv++] = 0x00; pes[pv++] = 0x80; pes[pv++] = 0x00; pes[pv++] = 0x00;
        pes[pv++] = 0x00; pes[pv++] = 0x00; pes[pv++] = 0x00; pes[pv++] = 0x01;
        pes[pv++] = 0x65; pes[pv++] = 0x88; pes[pv++] = 0x84;
        uint8_t ts[188], rtp[512];
        build_ts_packet(ts, ICCOA_TS_FALLBACK_VIDEO_PID, 1, 0, pes, pv);
        size_t rlen = wrap_rtp_tcp(rtp, sizeof(rtp), 1u, 90000u, 1, ts, sizeof(ts));
        phone_send_mux_frame(&pipe, CH_RTP, rtp, rlen);
        drain_car_poll(sess);

        /* Hangup #1 (CallInfo IDLE) + Hangup #2 (NotifyPhoneState IDLE 396ms later) while 104 active */
        ci.call_state = ICCOA_CALL_IDLE;
        CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 607u, pb, pbl) == ICCOA_OK);
        iccoa_pb_notify_phone_state_t npst;
        memset(&npst, 0, sizeof(npst));
        npst.cs = ICCOA_CALL_IDLE;
        CHECK(iccoa_pb_encode_notify_phone_state(&npst, pb, sizeof(pb), &pbl) == ICCOA_OK);
        CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_PHONE_STATE,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND, 608u, pb, pbl) == ICCOA_OK);
        drain_car_poll(sess);

        /* Still deferred while active_conn==104; focus_held STILL 1 (not torn down / re-requested!) */
        iccoa_session_stats_t sst;
        iccoa_session_get_stats(sess, &sst);
        iccoa_audio_get_stats(au, &ast);
        CHECK(sst.pending_post_call_reacquire == true && ast.focus_held == 1 && ast.active_conn == 167);

        /* Vehicle DSI auto-resumes activeConn=167 -> clears pending without resetting focus_held! */
        vst.active_conn = 167;
        vst.active_ent_conn = 167;
        iccoa_session_on_vehicle_status(sess, &vst);
        iccoa_session_get_stats(sess, &sst);
        iccoa_audio_get_stats(au, &ast);
        CHECK(sst.pending_post_call_reacquire == false && ast.focus_held == 1 && ast.phone_call_active == 0);

        /* ---- 12c: P1-2 Boot-muted (activeConn=8) -> user unmutes (activeConn=167) unblocks L2 watchdog ---- */
        vst.active_conn = 8;
        iccoa_session_on_vehicle_status(sess, &vst);
        iccoa_audio_silence_telemetry_t tel;
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.muted == 1);

        vst.active_conn = 167;
        iccoa_session_on_vehicle_status(sess, &vst);
        iccoa_audio_get_silence_telemetry(au, &tel);
        CHECK(tel.muted == 0);

        /* ---- 12e: P2-a E2E CallInfo IDLE hangup edge immediately releases Mode C TEL6/168 via :6035 ---- */
        {
            v18_e2e_tel_mock_t tm;
            memset(&tm, 0, sizeof(tm));
            tm.now_ms = 90000ULL;
            iccoa_audio_focus_hooks_t thooks = {
                v18_e2e_tel_http_get, v18_e2e_tel_now_ms, v18_e2e_tel_sleep_ms, &tm
            };
            iccoa_audio_set_use_tel6(au, true);
            iccoa_audio_set_focus_hooks(au, &thooks);

            /* Enter HFP 104 + CallInfo ACTIVE + 3 frames of MEDIA 57229 type=2 -> activates TEL6/168 via :6035 */
            vst.active_conn = 104;
            vst.active_ent_conn = 167;
            iccoa_session_on_vehicle_status(sess, &vst);

            ci.call_state = ICCOA_CALL_ACTIVE;
            CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
            CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                      ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND, 610u, pb, pbl) == ICCOA_OK);
            for (uint32_t k = 0; k < 3u; k++) {
                CHECK(phone_send_ucar_enc(&pipe, &pc, sk, CH_MEDIA,
                                          ICCOA_CAT_AUDIO, ICCOA_AUDIO_STREAM_MODEM_CALL,
                                          ICCOA_FMT_RAW, ICCOA_MSG_SEND, 611u + k,
                                          call_pcm_le, sizeof(call_pcm_le)) == ICCOA_OK);
            }
            drain_car_poll(sess);
            iccoa_audio_drive_tel_probe_sync(au);
            iccoa_audio_get_stats(au, &ast);
            CHECK(ast.tel_focus_held == 1 && tm.probe_6035 == 1 && tm.any_6030 == 0);

            /* S26U sends CallInfo IDLE hangup at EXACTLY same timestamp (0ms elapsed — no 600ms wait!) */
            ci.call_state = ICCOA_CALL_IDLE;
            CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
            CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                      ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND, 615u, pb, pbl) == ICCOA_OK);
            drain_car_poll(sess);
            iccoa_audio_drive_tel_release_sync(au);
            iccoa_audio_get_stats(au, &ast);
            CHECK(ast.tel_focus_held == 0 && tm.rel_6035 == 1 && tm.any_6030 == 0);
            CHECK(ast.focus_held == 1 && ast.active_conn == 167);
            iccoa_audio_set_use_tel6(au, false);
            iccoa_audio_set_focus_hooks(au, NULL);
        }

        /* ---- 12f: v1.9.1 P0-A4 E2E: HMI VIEW_RECT(0) during active call DEFERS ent=167 release until hangup! ---- */
        {
            /* Arm active projection (video_claimed=true) so VIEW_RECT gating mirrors real casting */
            const uint32_t CH_RTP_12F = 11u;
            phone_send_ch1_create(&pipe, ICCOA_PORT_RTP, (int32_t)CH_RTP_12F,
                                  ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
            drain_car_poll(sess);
            uint8_t dummy_rtp[16] = { 0x00, 0x0E, 0x80, 0x21, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
            phone_send_mux_frame(&pipe, CH_RTP_12F, dummy_rtp, sizeof(dummy_rtp));
            drain_car_poll(sess);

            vst.active_conn = 167;
            vst.active_ent_conn = 167;
            iccoa_session_on_vehicle_status(sess, &vst);
            /* Make sure session saw a visible rect so cold-start grace doesn't mask VIEW_RECT(0) */
            iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 0, 0, 1664, 736);
            iccoa_audio_set_test_focus_state(au, 1, 0);

            /* Start active call (CallInfo ACTIVE) */
            ci.call_state = ICCOA_CALL_ACTIVE;
            CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
            CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                      ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND, 620u, pb, pbl) == ICCOA_OK);
            drain_car_poll(sess);

            /* Pure HMI occlusion (VIEW_RECT(0) >= 800ms debounce) while call is active -> MUST KEEP focus_want==1! */
            iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
            CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1000u) == ICCOA_OK);
            iccoa_session_stats_t sst_occ;
            iccoa_session_get_stats(sess, &sst_occ);
            iccoa_audio_get_stats(au, &ast);
            CHECK(sst_occ.view_occluded == true && sst_occ.foreground == false);
            CHECK(ast.focus_want == 1 && ast.call_session_active == 1);

            /* Hangup while still occluded -> completes deferred ent=167 release immediately! */
            ci.call_state = ICCOA_CALL_IDLE;
            CHECK(iccoa_pb_encode_call_info(&ci, pb, sizeof(pb), &pbl) == ICCOA_OK);
            CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                                      ICCOA_CAT_CONTROL, ICCOA_CTRL_CALL_INFO,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND, 621u, pb, pbl) == ICCOA_OK);
            drain_car_poll(sess);
            iccoa_audio_get_stats(au, &ast);
            CHECK(ast.focus_want == 0 && ast.call_session_active == 0);
        }

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_audio_destroy(au);
        iccoa_crypto_free(&cc);
        iccoa_crypto_free(&pc);
    }

    /* ---- 12d: P2 USB_UNPLUGGED clean disconnect classification (not IO_ERROR / not soft_reset) ---- */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        iccoa_crypto_ctx_t cc;
        CHECK(iccoa_crypto_init(&cc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);

        iccoa_transport_t tr = { &g_v18_unplug_ops, NULL };
        iccoa_session_options_t so;
        memset(&so, 0, sizeof(so));
        so.cfg = &cfg; so.crypto = &cc;
        so.disable_bridge_flags = true;
        iccoa_session_t *sess = iccoa_session_create(tr, &so);
        CHECK(sess != NULL);

        CHECK(iccoa_session_poll_once(sess, 50u) == ICCOA_ERR_USB_UNPLUGGED);
        iccoa_session_stats_t sst;
        iccoa_session_get_stats(sess, &sst);
        CHECK(!iccoa_session_is_alive(sess));
        CHECK(sst.last_disconnect_reason == ICCOA_ERR_USB_UNPLUGGED);
        CHECK(sst.need_usb_soft_reset == false);

        iccoa_session_destroy(sess);
        iccoa_crypto_free(&cc);
    }
}

static int test_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool test_b64_decode(const uint8_t *in, size_t in_len,
                            uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!in || !out || !out_len || (in_len % 4u) != 0u) return false;
    size_t o = 0u;
    for (size_t i = 0u; i < in_len; i += 4u) {
        int a = test_b64_val(in[i]);
        int b = test_b64_val(in[i + 1u]);
        int c = (in[i + 2u] == '=') ? -2 : test_b64_val(in[i + 2u]);
        int d = (in[i + 3u] == '=') ? -2 : test_b64_val(in[i + 3u]);
        if (a < 0 || b < 0 || c == -1 || d == -1) return false;
        if (o >= out_cap) return false;
        out[o++] = (uint8_t)((a << 2) | (b >> 4));
        if (c >= 0) {
            if (o >= out_cap) return false;
            out[o++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2));
            if (d >= 0) {
                if (o >= out_cap) return false;
                out[o++] = (uint8_t)(((c & 0x03) << 6) | d);
            }
        }
    }
    *out_len = o;
    return true;
}

static bool test_parse_i8_json_array(const char *json, const char *key,
                                     uint8_t *out, size_t out_cap, size_t *out_len) {
    const char *p = strstr(json, key);
    if (!p) return false;
    p = strchr(p, '[');
    if (!p) return false;
    p++;
    size_t n = 0u;
    while (*p != '\0' && *p != ']') {
        while (*p == ' ' || *p == ',') p++;
        if (*p == ']') break;
        char *endp = NULL;
        long v = strtol(p, &endp, 10);
        if (endp == p || v < -128L || v > 127L) return false;
        if (n >= out_cap) return false;
        out[n++] = (uint8_t)(int8_t)v;
        p = endp;
    }
    if (*p != ']') return false;
    *out_len = n;
    return true;
}

static void test_suite_vivo_cert_57249_and_originos6_compat(void) {
    /* ---- 13a. vivo/iQOO (0x2D95) UMASS CD-ROM AOA probe allowed; Samsung T7 SSD (0x04E8) strictly blocked ---- */
    {
        const uint8_t umass_only[1] = { 0x08u };
        CHECK(iccoa_usb_vid_allows_umass_aoa_probe(0x2D95u) == true);
        CHECK(iccoa_usb_vid_allows_umass_aoa_probe(0x04E8u) == false);
        CHECK(iccoa_usb_should_probe_aoa(0x2D95u, 0x6012u, 0x00u, umass_only, 1u) == true);
        CHECK(iccoa_usb_should_probe_aoa(0x04E8u, 0x6860u, 0x00u, umass_only, 1u) == false);
        CHECK(iccoa_usb_should_probe_aoa(0x0BDAu, 0x8771u, 0xE0u, NULL, 0u) == false);
    }

    const char *pdir = "build/test_cert57249_persist";
    const char *custom_cert_path = "build/test_cert57249_persist/car_cert.b64";
#ifdef _WIN32
    (void)_mkdir("build");
    (void)_mkdir(pdir);
#else
    (void)mkdir("build", 0755);
    (void)mkdir(pdir, 0755);
#endif
    remove("build/test_cert57249_persist/car_id.bin");
    remove("build/test_cert57249_persist/car_key.bin");
    remove("build/test_cert57249_persist/peers.bin");
    remove(custom_cert_path);

    /* ---- 13b. Exact vivo/iQOO OriginOS 6 timeline: AUTH CONFIRMED -> CERT(57249) opens ---- */
    {
        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", pdir);

        iccoa_crypto_ctx_t cc, pc;
        CHECK(iccoa_crypto_init(&cc, pdir) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                  = &cfg;
        sopts.crypto               = &cc;
        sopts.disable_bridge_flags = true;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);

        /* Pre-AUTH idle watchdog is extended to 30s, then tightens to 12s after AUTH */
        CHECK(iccoa_mux_get_effective_idle_timeout(iccoa_session_get_mux(sess)) == ICCOA_USB_PREAUTH_IDLE_TIMEOUT_MS);

        uint8_t sk[16];
        uint32_t ch_ctrl = 0u;
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &pc, false, false, sk, &ch_ctrl));
        CHECK(iccoa_mux_get_effective_idle_timeout(iccoa_session_get_mux(sess)) == ICCOA_USB_IDLE_TIMEOUT_MS);

        /* Non-vivo baseline: CERT(57249) not opened yet -> cert_tx MUST be 0 */
        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.cert_tx == 0u);

        /* vivo X200 Pro mini / iQOO opens CERT(57249) as SERVER right after AUTH+CONTROL */
        phone_send_ch1_create(&pipe, ICCOA_PORT_CERT, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);

        uint32_t ch_cert = 0u;
        uint8_t cert_wire[4600];
        size_t cert_wire_len = 0u;
        uint32_t rch = 0u;
        uint8_t rbuf[4600];
        size_t rlen = 0u;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u) {
                iccoa_mux_create_sock_msg_t cm;
                CHECK(iccoa_mux_unpack_create_sock(rbuf, &cm) == ICCOA_OK);
                if (cm.port == ICCOA_PORT_CERT && cm.socket_type == ICCOA_MUX_SOCK_TYPE_CLIENT) {
                    ch_cert = (uint32_t)cm.channel_id;
                }
            } else if (ch_cert != 0u && rch == ch_cert) {
                CHECK(rlen <= sizeof(cert_wire));
                memcpy(cert_wire, rbuf, rlen);
                cert_wire_len = rlen;
            }
        }
        CHECK(ch_cert != 0u);
        CHECK(cert_wire_len > ICCOA_UCAR_HEADER_SIZE);

        /* Verify exact 20B UCar header wire bytes */
        CHECK(cert_wire[12] == 0x02u);
        CHECK(cert_wire[13] == 0x06u);
        CHECK(cert_wire[14] == 0x00u && cert_wire[15] == 0x01u);

        iccoa_ucar_header_t chdr;
        CHECK(iccoa_ucar_unpack_header(cert_wire, &chdr) == ICCOA_OK);
        CHECK(chdr.source      == ICCOA_SRC_CAR);
        CHECK(chdr.category    == ICCOA_CAT_CERT);
        CHECK(chdr.method      == ICCOA_CERT_METHOD_CERTIFICATE);
        CHECK(chdr.data_format == ICCOA_FMT_PB3);
        CHECK(chdr.msg_type    == ICCOA_MSG_SEND);

        uint8_t dec_pkt[4600];
        size_t dec_len = 0u;
        CHECK(iccoa_ucar_decrypt_message(sk, cert_wire, cert_wire_len,
                                         dec_pkt, sizeof(dec_pkt), &dec_len) == ICCOA_OK);
        CHECK(dec_len > ICCOA_UCAR_HEADER_SIZE);

        /* Decode UCarProto.CarCertificate -> exact 2,120 B official ccd.data */
        iccoa_pb_car_certificate_t cert_pb;
        CHECK(iccoa_pb_decode_car_certificate(dec_pkt + ICCOA_UCAR_HEADER_SIZE,
                                              dec_len - ICCOA_UCAR_HEADER_SIZE,
                                              &cert_pb) == ICCOA_OK);
        CHECK(cert_pb.content != NULL && cert_pb.content_len == 2120u);

        static const uint8_t k_expect_ccd_sha256[32] = {
            0x90u, 0xb0u, 0xa1u, 0xb0u, 0xd4u, 0xc7u, 0xe4u, 0x71u,
            0xa8u, 0x6bu, 0xf7u, 0xc7u, 0x09u, 0x88u, 0x32u, 0x07u,
            0x17u, 0x50u, 0x67u, 0x39u, 0x67u, 0xefu, 0xc6u, 0x50u,
            0xdbu, 0xe6u, 0xd5u, 0xa3u, 0x81u, 0x58u, 0x46u, 0x65u
        };
        uint8_t got_sha256[32];
        CHECK(iccoa_crypto_sha256(cert_pb.content, cert_pb.content_len, got_sha256) == ICCOA_OK);
        CHECK(memcmp(got_sha256, k_expect_ccd_sha256, 32u) == 0);

        uint8_t outer_json[4096];
        size_t outer_len = 0u;
        CHECK(test_b64_decode(cert_pb.content, cert_pb.content_len,
                              outer_json, sizeof(outer_json) - 1u, &outer_len));
        CHECK(outer_len == 1589u);
        outer_json[outer_len] = '\0';
        const char *ojs = (const char *)outer_json;
        CHECK(strstr(ojs, "\"version\":1") != NULL);
        CHECK(strstr(ojs, "\"cryptoConfigIndex\":\"o-5T4plzjMmcilZs\"") != NULL);
        CHECK(strstr(ojs, "\"signAlgorithm\":\"SHA256withRSA\"") != NULL);

        uint8_t inner_bytes[512];
        size_t inner_len = 0u;
        CHECK(test_parse_i8_json_array(ojs, "\"content\":", inner_bytes, sizeof(inner_bytes) - 1u, &inner_len));
        CHECK(inner_len == 147u);
        inner_bytes[inner_len] = '\0';
        const char *ijs = (const char *)inner_bytes;
        CHECK(strstr(ijs, "\"vendor_id\":\"0001\"") != NULL);
        CHECK(strstr(ijs, "\"product_id\":\"0001\"") != NULL);
        CHECK(strcmp(cfg.model_id, "00010001") == 0);

        uint8_t sig_bytes[320];
        size_t sig_len = 0u;
        CHECK(test_parse_i8_json_array(ojs, "\"signature\":", sig_bytes, sizeof(sig_bytes), &sig_len));
        CHECK(sig_len == 256u);

        iccoa_session_get_stats(sess, &st);
        CHECK(st.cert_tx == 1u);

        /* Steering wheel MEDIA_NEXT (87) must route via encrypted CONTROL(12), not UIBC JSON */
        iccoa_session_on_key_event(sess, ICCOA_KEY_ACTION_CLICK, ICCOA_KEYCODE_MEDIA_NEXT,
                                   ICCOA_KEY_SRC_KEYPANEL, 120, 0);
        int next_ctrl_cnt = 0;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch == ch_ctrl &&
                iccoa_ucar_decrypt_message(sk, rbuf, rlen, dec_pkt, sizeof(dec_pkt), &dec_len) == ICCOA_OK &&
                iccoa_ucar_unpack_header(dec_pkt, &chdr) == ICCOA_OK &&
                chdr.method == ICCOA_CTRL_CUSTOM_KEY_EVENT) {
                iccoa_pb_custom_key_event_t kev;
                if (iccoa_pb_decode_custom_key_event(dec_pkt + 20u, dec_len - 20u, &kev) == ICCOA_OK &&
                    kev.keycode == ICCOA_KEYCODE_MEDIA_NEXT) {
                    next_ctrl_cnt++;
                }
            }
        }
        CHECK(next_ctrl_cnt == 2);

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_crypto_free(&cc);
        iccoa_crypto_free(&pc);
    }

    /* ---- 13c. Out-of-order: CERT(57249) opened BEFORE AUTH CONFIRMED + custom car_cert.b64 override ---- */
    {
        const char *custom_b64 = "eyJ2ZXJzaW9uIjoxfQ==\r\n";
        FILE *cfp = fopen(custom_cert_path, "wb");
        CHECK(cfp != NULL);
        CHECK(fwrite(custom_b64, 1u, strlen(custom_b64), cfp) == strlen(custom_b64));
        fclose(cfp);

        iccoa_config_t cfg;
        iccoa_config_init_defaults(&cfg);
        snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", pdir);

        iccoa_crypto_ctx_t cc, pc;
        CHECK(iccoa_crypto_init(&cc, pdir) == ICCOA_OK);
        CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);
        CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);

        mock_aoa_pipe_t pipe;
        pipe_init(&pipe);
        iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };
        iccoa_session_config_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                  = &cfg;
        sopts.crypto               = &cc;
        sopts.disable_bridge_flags = true;

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        CHECK(sess != NULL);

        phone_send_ch1_create(&pipe, ICCOA_PORT_CERT, -1, ICCOA_MUX_SOCK_TYPE_SERVER, ICCOA_MUX_MSG_TYPE_UCAR);
        drain_car_poll(sess);
        uint32_t ch_cert = iccoa_mux_get_channel_for_port(iccoa_session_get_mux(sess), ICCOA_PORT_CERT);
        CHECK(ch_cert != 0u);
        iccoa_session_stats_t st;
        iccoa_session_get_stats(sess, &st);
        CHECK(st.cert_tx == 0u);

        uint32_t rch = 0u; uint8_t rbuf[4600]; size_t rlen = 0u;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            CHECK(rch != ch_cert);
        }

        uint8_t sk[16];
        uint32_t ch_ctrl = 0u;
        CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &pc, false, true, sk, &ch_ctrl));

        iccoa_session_get_stats(sess, &st);
        CHECK(st.cert_tx == 1u);

        bool got_custom_cert = false;
        while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
            if (rch != ch_cert) continue;
            uint8_t dec_pkt[512];
            size_t dec_len = 0u;
            CHECK(iccoa_ucar_decrypt_message(sk, rbuf, rlen, dec_pkt, sizeof(dec_pkt), &dec_len) == ICCOA_OK);
            iccoa_pb_car_certificate_t cert_pb;
            CHECK(iccoa_pb_decode_car_certificate(dec_pkt + ICCOA_UCAR_HEADER_SIZE,
                                                  dec_len - ICCOA_UCAR_HEADER_SIZE,
                                                  &cert_pb) == ICCOA_OK);
            CHECK(cert_pb.content_len == 20u);
            CHECK(memcmp(cert_pb.content, "eyJ2ZXJzaW9uIjoxfQ==", 20u) == 0);
            got_custom_cert = true;
        }
        CHECK(got_custom_cert == true);

        iccoa_session_destroy(sess);
        pipe_free(&pipe);
        iccoa_crypto_free(&cc);
        iccoa_crypto_free(&pc);
    }

    remove(custom_cert_path);
    remove("build/test_cert57249_persist/car_id.bin");
    remove("build/test_cert57249_persist/car_key.bin");
    remove("build/test_cert57249_persist/peers.bin");
}

static void test_suite_v2016_bg_nav_audio_and_baidu_hud(void) {
    const char *pdir = "build/test_cert57249_persist";
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", pdir);

    iccoa_crypto_ctx_t cc, pc;
    CHECK(iccoa_crypto_init(&cc, pdir) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&pc, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&cc, &cfg) == ICCOA_OK);

    mock_aoa_pipe_t pipe;
    pipe_init(&pipe);
    iccoa_transport_t tr = { &g_mock_pipe_ops, &pipe };

    iccoa_audio_t *audio = iccoa_audio_create(NULL);
    CHECK(audio != NULL);
    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.hud_state_path = "build/test_v2016_hud.state";
    iccoa_vehicle_t *veh = iccoa_vehicle_create(&vcfg);
    CHECK(veh != NULL);

    iccoa_session_config_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                  = &cfg;
    sopts.crypto               = &cc;
    sopts.audio                = audio;
    sopts.vehicle              = veh;
    sopts.disable_bridge_flags = true;
    sopts.flag_native59_path   = "build/test_v2016_nonexistent_n59";
    sopts.heartbeat_ms         = 60000u;

    iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
    CHECK(sess != NULL);

    uint8_t sk[16];
    uint32_t ch_ctrl = 0u;
    CHECK(v14_do_auth_and_control(sess, &pipe, &cfg, &pc, false, false, sk, &ch_ctrl));

    /* Open RTSP(7236) and drive M1->M2->M3->M5->M6->M7 200 OK so video_claimed=true */
    uint32_t ch_rtsp = 0u;
    phone_send_ch1_create(&pipe, ICCOA_PORT_RTSP, -1, ICCOA_MUX_SOCK_TYPE_CLIENT, ICCOA_MUX_MSG_TYPE_RAW);
    drain_car_poll(sess);
    uint32_t rch = 0u; uint8_t rbuf[4600]; size_t rlen = 0u;
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {
        if (rch == ICCOA_MUX_CH_CONTROL_MUX && rlen == 10u) {
            iccoa_mux_create_sock_msg_t cm;
            if (iccoa_mux_unpack_create_sock(rbuf, &cm) == ICCOA_OK && cm.port == ICCOA_PORT_RTSP) {
                ch_rtsp = (uint32_t)cm.channel_id;
            }
        }
    }
    CHECK(ch_rtsp != 0u);
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m1, strlen(m1));
    drain_car_poll(sess);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {}
    const char *m2_ok = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nPublic: org.wfa.wfd1.0\r\n\r\n";
    const char *m3_b  = "wfd_video_formats\r\n";
    char m3_q[256];
    snprintf(m3_q, sizeof(m3_q),
             "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m3_b), m3_b);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m2_ok, strlen(m2_ok));
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m3_q, strlen(m3_q));
    drain_car_poll(sess);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {}
    const char *m5_b = "wfd_trigger_method: SETUP\r\n";
    char m5_req[256];
    snprintf(m5_req, sizeof(m5_req),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\n"
             "Content-Type: text/parameters\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(m5_b), m5_b);
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m5_req, strlen(m5_req));
    drain_car_poll(sess);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {}
    const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: V2016\r\nTransport: RTP/AVP/TCP;unicast;client_port=15550\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m6_ok, strlen(m6_ok));
    drain_car_poll(sess);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {}
    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: V2016\r\n\r\n";
    phone_send_mux_frame(&pipe, ch_rtsp, (const uint8_t *)m7_ok, strlen(m7_ok));
    drain_car_poll(sess);
    while (phone_recv_mux_frame(&pipe, &rch, rbuf, sizeof(rbuf), &rlen)) {}
    iccoa_session_stats_t st;
    iccoa_session_get_stats(sess, &st);
    CHECK(st.rtsp_playing && st.video_active);

    /* Establish visible foreground + active entertainment focus on 167 */
    iccoa_vehicle_status_t vst;
    memset(&vst, 0, sizeof(vst));
    vst.effective_night = -1;
    vst.active_conn     = 167;
    vst.active_ent_conn = 167;
    iccoa_session_on_vehicle_status(sess, &vst);
    iccoa_audio_focus_begin(audio);
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);

    /* 1. Start Baidu navigation with distance + direction_icon + empty op */
    uint8_t pb_buf[256];
    size_t pb_len = 0u;
    iccoa_pb_notify_nav_info_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.is_navigating = true;
    snprintf(nav.distance, sizeof(nav.distance), "500");
    snprintf(nav.distance_unit, sizeof(nav.distance_unit), "m");
    snprintf(nav.where, sizeof(nav.where), "\xE9\x95\xBF\xE5\xAE\x89\xE8\xA1\x97");
    static const uint8_t icon_hdr[4] = { 0x89u, 0x50u, 0x4Eu, 0x47u };
    nav.direction_icon = icon_hdr;
    nav.direction_icon_len = sizeof(icon_hdr);
    CHECK(iccoa_pb_encode_notify_nav_info(&nav, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                              ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_NAVIGATION_INFO,
                              ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 301u, pb_buf, pb_len) == ICCOA_OK);
    drain_car_poll(sess);

    /* 2. Switch center screen away (VIEW_RECT=0) during active navigation ->
     *    foreground flips false, BUT audio focus MUST stay held (bg_focus_released=false, focus_want=1)! */
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 900u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.foreground == false && st.view_occluded == true);
    CHECK(st.bg_focus_released == false);
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(audio, &ast);
    CHECK(ast.focus_want == 1);

    /* 3. A TTS prompt ends in background while nav is still active -> focus MUST remain held! */
    iccoa_pb_notify_audio_player_state_t ap;
    memset(&ap, 0, sizeof(ap));
    ap.type  = ICCOA_AUDIO_TTS;
    ap.state = ICCOA_AUDIO_STATE_STOP;
    CHECK(iccoa_pb_encode_notify_audio_player_state(&ap, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                              ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE,
                              ICCOA_FMT_PB3, ICCOA_MSG_SEND, 302u, pb_buf, pb_len) == ICCOA_OK);
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.bg_focus_released == false);
    iccoa_audio_get_stats(audio, &ast);
    CHECK(ast.focus_want == 1);

    /* 4. OEM Radio (active_ent_conn=20) takes focus while occluded -> MUST yield immediately! */
    vst.active_conn     = 20;
    vst.active_ent_conn = 20;
    iccoa_session_on_vehicle_status(sess, &vst);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.bg_focus_released == true);
    iccoa_audio_get_stats(audio, &ast);
    CHECK(ast.focus_want == 0);

    /* 5. Return to FG (focus restored on 167), hide again, then end nav -> MUST release cleanly! */
    vst.active_conn     = 167;
    vst.active_ent_conn = 167;
    iccoa_session_on_vehicle_status(sess, &vst);
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
    iccoa_audio_focus_begin(audio);
    iccoa_session_on_view_rect(sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 900u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.bg_focus_released == false);

    memset(&nav, 0, sizeof(nav));
    nav.is_navigating = false;
    CHECK(iccoa_pb_encode_notify_nav_info(&nav, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                              ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_NAVIGATION_INFO,
                              ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC, 303u, pb_buf, pb_len) == ICCOA_OK);
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.bg_focus_released == true);
    iccoa_audio_get_stats(audio, &ast);
    CHECK(ast.focus_want == 0);

    /* 6. Background TTS prompt starts when no OEM media took focus -> auto-reacquire focus! */
    memset(&ap, 0, sizeof(ap));
    ap.type  = ICCOA_AUDIO_TTS;
    ap.state = ICCOA_AUDIO_STATE_START;
    CHECK(iccoa_pb_encode_notify_audio_player_state(&ap, pb_buf, sizeof(pb_buf), &pb_len) == ICCOA_OK);
    CHECK(phone_send_ucar_enc(&pipe, &pc, sk, ch_ctrl,
                              ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE,
                              ICCOA_FMT_PB3, ICCOA_MSG_SEND, 304u, pb_buf, pb_len) == ICCOA_OK);
    drain_car_poll(sess);
    iccoa_session_get_stats(sess, &st);
    CHECK(st.bg_focus_released == false);
    iccoa_audio_get_stats(audio, &ast);
    CHECK(ast.focus_want == 1);

    /* Cleanup */
    iccoa_session_destroy(sess);
    iccoa_vehicle_destroy(veh);
    iccoa_audio_destroy(audio);
    pipe_free(&pipe);
    iccoa_crypto_free(&cc);
    iccoa_crypto_free(&pc);
    remove("build/test_v2016_hud.state");
}

int main(void) {
    (void)iccoa_log_init(NULL, ICCOA_LOG_WARN, false);
    printf("=== touareg-iccoa v2.0.17 End-to-End S26U + vivo/iQOO (OriginOS 6) Integration Test ===\n");
    RUN_SUITE(test_suite_usb_filters_and_aoa_serial);
    RUN_SUITE(test_suite_e2e_s26u_full_session_and_quick_reconnect);
    RUN_SUITE(test_suite_v11_aoa_wire_and_urb_validation);
    RUN_SUITE(test_suite_v11_aoa_probe_scheduler);
    RUN_SUITE(test_suite_v11_persist_dir_retry);
    RUN_SUITE(test_suite_v12_mux_two_write_urb_classify_and_apple_tracker);
    RUN_SUITE(test_suite_v12_carplay_arbitration);
    RUN_SUITE(test_suite_v13_rtsp_status_touch_and_fg_state_machine);
    RUN_SUITE(test_suite_v14_rtsp_delay_gate_and_adaptive_stages);
    RUN_SUITE(test_suite_v15_idr_view_debounce_and_usb_stability);
    RUN_SUITE(test_suite_v16_pcm_faad2_silence_watchdog_and_zombie_reset);
    RUN_SUITE(test_suite_v18_call_routing_mute_sync_and_usb_unplug);
    RUN_SUITE(test_suite_vivo_cert_57249_and_originos6_compat);
    RUN_SUITE(test_suite_v2016_bg_nav_audio_and_baidu_hud);
    printf("=== Summary: %d passed, %d failed ===\n", g_suite_pass, g_suite_fail);
    iccoa_log_close();
    return (g_suite_fail == 0) ? 0 : 1;
}
