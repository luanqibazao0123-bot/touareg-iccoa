#ifdef _WIN32
#include <sys/utime.h>
#else
#include <utime.h>
#endif
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iccoa_common.h"
#include "iccoa_mpegts.h"
#include "iccoa_nvdec.h"
#include "iccoa_audio.h"
#include "iccoa_vehicle.h"

/* ============================================================================
 * Test Helpers: BitWriter (ISO 14496-3 ADTS AAC-LC), MPEG-TS & RTP Builders
 * ============================================================================ */

static int g_tests_passed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   bit_pos;
} bitw_t;

static void bw_init(bitw_t *bw, uint8_t *buf, size_t cap) {
    memset(buf, 0, cap);
    bw->buf = buf;
    bw->cap = cap;
    bw->bit_pos = 0;
}

static void bw_put(bitw_t *bw, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        size_t byte_i = bw->bit_pos >> 3;
        int bit_i = 7 - (int)(bw->bit_pos & 7u);
        CHECK(byte_i < bw->cap);
        if ((val >> i) & 1u) {
            bw->buf[byte_i] |= (uint8_t)(1u << bit_i);
        }
        bw->bit_pos++;
    }
}

/* Synthesize a 100% ISO/IEC 14496-3 compliant 48kHz stereo ADTS AAC-LC frame
 * with real non-zero MDCT coefficients (decoded by FAAD2 2.11 to 1024 stereo samples). */
static size_t build_valid_adts_aac_48k_stereo(uint8_t *out, size_t cap,
                                              uint8_t global_gain, uint8_t hcb1_code5,
                                              int extra_fil_bytes) {
    uint8_t payload[64];
    bitw_t bw;
    bw_init(&bw, payload, sizeof(payload));

    /* ID_CPE (1), tag=0, common_window=1 */
    bw_put(&bw, 1u, 3);
    bw_put(&bw, 0u, 4);
    bw_put(&bw, 1u, 1);

    /* ics_info(): reserved=0, ONLY_LONG_SEQUENCE=0, sine_win=0, max_sfb=1, predictor=0 */
    bw_put(&bw, 0u, 1);
    bw_put(&bw, 0u, 2);
    bw_put(&bw, 0u, 1);
    bw_put(&bw, 1u, 6);
    bw_put(&bw, 0u, 1);

    /* ms_mask_present = 0 */
    bw_put(&bw, 0u, 2);

    /* Two channels (L and R) in CPE */
    for (int ch = 0; ch < 2; ch++) {
        bw_put(&bw, global_gain, 8);
        /* section_data: cb=1 (signed quad lav=1), sect_len_incr=1 (1 sfb) */
        bw_put(&bw, 1u, 4);
        bw_put(&bw, 1u, 5);
        /* scale_factor_data: hcb_sf delta=0 is 1-bit '0' */
        bw_put(&bw, 0u, 1);
        /* pulse=0, tns=0, gain_control=0 */
        bw_put(&bw, 0u, 1);
        bw_put(&bw, 0u, 1);
        bw_put(&bw, 0u, 1);
        /* spectral_data: sfb 0 has 4 spectral lines -> 1 quad codeword from hcb1 (5 bits, e.g. 10000..10111) */
        bw_put(&bw, (uint32_t)(hcb1_code5 & 0x1Fu), 5);
    }

    /* Optional ID_FIL (6) padding so multiple frames can have distinct lengths */
    if (extra_fil_bytes > 0 && extra_fil_bytes <= 14) {
        bw_put(&bw, 6u, 3); /* ID_FIL */
        bw_put(&bw, (uint32_t)extra_fil_bytes, 4);
        for (int i = 0; i < extra_fil_bytes; i++) {
            bw_put(&bw, 0x00u, 8);
        }
    }

    /* ID_END (7) */
    bw_put(&bw, 7u, 3);

    size_t pl_bytes = (bw.bit_pos + 7u) / 8u;
    size_t total_len = 7u + pl_bytes;
    CHECK(total_len <= cap);

    /* 7-byte ADTS header: MPEG-4 (ID=0), layer=00, protection_absent=1, AAC-LC(profile=1),
     * sf_idx=3 (48000Hz), ch_cfg=2 (stereo), buffer_fullness=0x7FF, num_rdb=0 */
    out[0] = 0xFFu;
    out[1] = 0xF1u; /* sync(4) | ID=0 | layer=00 | prot_abs=1 */
    out[2] = (uint8_t)((1u << 6) | (3u << 2) | 0u); /* profile=1 (LC), sf_idx=3 (48k), priv=0, ch_hi=0 */
    out[3] = (uint8_t)((2u << 6) | ((total_len >> 11) & 0x03u));
    out[4] = (uint8_t)((total_len >> 3) & 0xFFu);
    out[5] = (uint8_t)(((total_len & 0x07u) << 5) | 0x1Fu);
    out[6] = 0xFCu; /* fullness_lo(6)=111111 | num_blocks=00 */
    memcpy(out + 7u, payload, pl_bytes);
    return total_len;
}

static void build_ts_pkt(uint8_t pkt[188], uint16_t pid, int pusi, uint8_t cc,
                         const uint8_t *pl, size_t pl_len) {
    CHECK(pl_len <= 184u);
    memset(pkt, 0xFF, 188u);
    pkt[0] = 0x47u;
    pkt[1] = (uint8_t)((pusi ? 0x40u : 0x00u) | ((pid >> 8) & 0x1Fu));
    pkt[2] = (uint8_t)(pid & 0xFFu);
    if (pl_len == 184u) {
        pkt[3] = (uint8_t)(0x10u | (cc & 0x0Fu)); /* payload only */
        memcpy(pkt + 4u, pl, 184u);
    } else {
        /* Adaptation field stuffing so exact payload bytes land at end of 188B TS packet */
        size_t pad = 184u - pl_len;
        pkt[3] = (uint8_t)(0x30u | (cc & 0x0Fu)); /* adaptation + payload */
        pkt[4] = (uint8_t)(pad - 1u);
        if (pad > 1u) {
            pkt[5] = 0x00u; /* AF flags */
            if (pad > 2u) memset(pkt + 6u, 0xFF, pad - 2u);
        }
        memcpy(pkt + 4u + pad, pl, pl_len);
    }
}

static void build_pat_ts(uint8_t pkt[188], uint16_t pmt_pid) {
    uint8_t sec[17];
    sec[0] = 0x00u; /* pointer_field */
    sec[1] = 0x00u; /* table_id = PAT */
    sec[2] = 0xB0u;
    sec[3] = 13u;   /* section_length = 5 + 4 + 4 */
    sec[4] = 0x00u; sec[5] = 0x01u; /* tsid */
    sec[6] = 0xC1u; /* current_next=1 */
    sec[7] = 0x00u; sec[8] = 0x00u;
    sec[9] = 0x00u; sec[10] = 0x01u; /* program_number = 1 */
    sec[11] = (uint8_t)(0xE0u | ((pmt_pid >> 8) & 0x1Fu));
    sec[12] = (uint8_t)(pmt_pid & 0xFFu);
    sec[13] = 0; sec[14] = 0; sec[15] = 0; sec[16] = 0; /* CRC placeholder */
    build_ts_pkt(pkt, 0x0000u, 1, 0, sec, sizeof(sec));
}

static void build_pmt_ts(uint8_t pkt[188], uint16_t pmt_pid, uint16_t vpid, uint16_t apid) {
    uint8_t sec[27];
    sec[0] = 0x00u; /* pointer_field */
    sec[1] = 0x02u; /* table_id = PMT */
    sec[2] = 0xB0u;
    sec[3] = 23u;   /* section_length = 9 + 5 + 5 + 4 */
    sec[4] = 0x00u; sec[5] = 0x01u; /* program_number = 1 */
    sec[6] = 0xC1u; /* current_next=1 */
    sec[7] = 0x00u; sec[8] = 0x00u;
    sec[9]  = (uint8_t)(0xE0u | ((vpid >> 8) & 0x1Fu)); /* PCR PID */
    sec[10] = (uint8_t)(vpid & 0xFFu);
    sec[11] = 0xF0u; sec[12] = 0x00u; /* program_info_length = 0 */
    /* ES 1: H.264 (0x1B) */
    sec[13] = ICCOA_TS_STREAM_H264;
    sec[14] = (uint8_t)(0xE0u | ((vpid >> 8) & 0x1Fu));
    sec[15] = (uint8_t)(vpid & 0xFFu);
    sec[16] = 0xF0u; sec[17] = 0x00u;
    /* ES 2: ADTS AAC (0x0F) */
    sec[18] = ICCOA_TS_STREAM_AAC_ADTS;
    sec[19] = (uint8_t)(0xE0u | ((apid >> 8) & 0x1Fu));
    sec[20] = (uint8_t)(apid & 0xFFu);
    sec[21] = 0xF0u; sec[22] = 0x00u;
    sec[23] = 0; sec[24] = 0; sec[25] = 0; sec[26] = 0;
    build_ts_pkt(pkt, pmt_pid, 1, 0, sec, sizeof(sec));
}

static size_t wrap_rtp_tcp(uint8_t *out, size_t cap, uint16_t seq, uint32_t ts,
                           int marker, int add_csrc_ext_pad,
                           const uint8_t *payload, size_t payload_len) {
    size_t hdr_len = 12u;
    if (add_csrc_ext_pad) hdr_len += 4u + 8u; /* 1 CSRC (4B) + 1 ext word (4+4=8B) */
    size_t pad_len = add_csrc_ext_pad ? 4u : 0u;
    size_t rtp_len = hdr_len + payload_len + pad_len;
    CHECK(2u + rtp_len <= cap);

    out[0] = (uint8_t)((rtp_len >> 8) & 0xFFu);
    out[1] = (uint8_t)(rtp_len & 0xFFu);

    uint8_t *r = out + 2u;
    r[0] = (uint8_t)(0x80u | (add_csrc_ext_pad ? (0x20u | 0x10u | 0x01u) : 0x00u)); /* V=2 */
    r[1] = (uint8_t)((marker ? 0x80u : 0x00u) | 33u); /* PT=33 (MP2T) */
    r[2] = (uint8_t)((seq >> 8) & 0xFFu);
    r[3] = (uint8_t)(seq & 0xFFu);
    r[4] = (uint8_t)((ts >> 24) & 0xFFu);
    r[5] = (uint8_t)((ts >> 16) & 0xFFu);
    r[6] = (uint8_t)((ts >> 8) & 0xFFu);
    r[7] = (uint8_t)(ts & 0xFFu);
    r[8] = 0x12u; r[9] = 0x34u; r[10] = 0x56u; r[11] = 0x78u; /* SSRC */

    size_t off = 12u;
    if (add_csrc_ext_pad) {
        /* 1 CSRC */
        r[off++] = 0xAAu; r[off++] = 0xBBu; r[off++] = 0xCCu; r[off++] = 0xDDu;
        /* Extension header: profile=0xBEDE, length=1 word (4B) */
        r[off++] = 0xBEu; r[off++] = 0xDEu; r[off++] = 0x00u; r[off++] = 0x01u;
        r[off++] = 0x11u; r[off++] = 0x22u; r[off++] = 0x33u; r[off++] = 0x44u;
    }
    memcpy(r + off, payload, payload_len);
    off += payload_len;
    if (pad_len > 0) {
        memset(r + off, 0, pad_len - 1u);
        r[off + pad_len - 1u] = (uint8_t)pad_len;
    }
    return 2u + rtp_len;
}

/* ============================================================================
 * Test 1: MPEG-TS PAT/PMT + Streaming Video PES (len=0) + AUD + NvDec Mock
 * ============================================================================ */

typedef struct {
    iccoa_nvdec_t *nv;
    uint8_t        vid_dump[4096];
    size_t         vid_dump_len;
    int            vid_cb_count;
    int            aud_flush_marker_cbs;
    int            aud_flush_idle_cbs;
    int            pmt_cb_count;
    uint16_t       pmt_vpid;
    uint16_t       pmt_apid;
} vid_test_sink_t;

static void on_vid_bytes(void *u, const uint8_t *data, size_t len, int64_t pts) {
    (void)pts;
    vid_test_sink_t *s = (vid_test_sink_t *)u;
    s->vid_cb_count++;
    if (s->vid_dump_len + len <= sizeof(s->vid_dump)) {
        memcpy(s->vid_dump + s->vid_dump_len, data, len);
        s->vid_dump_len += len;
    }
    (void)iccoa_nvdec_feed_bytes(s->nv, data, len);
}

static void on_vid_flush_aud(void *u, int from_idle) {
    vid_test_sink_t *s = (vid_test_sink_t *)u;
    if (from_idle) s->aud_flush_idle_cbs++;
    else           s->aud_flush_marker_cbs++;
    (void)iccoa_nvdec_flush_aud(s->nv);
}

static void on_pmt_upd(void *u, uint16_t vpid, uint8_t vtype, uint16_t apid, uint8_t atype) {
    (void)vtype; (void)atype;
    vid_test_sink_t *s = (vid_test_sink_t *)u;
    s->pmt_cb_count++;
    s->pmt_vpid = vpid;
    s->pmt_apid = apid;
}

static void test_mpegts_pat_pmt_and_streaming_video_aud(void) {
    printf("[TEST 1] MPEG-TS PAT/PMT + streaming video PES (len=0) + AUD flush + NvDec SPS/PPS...\n");

    vid_test_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    sink.nv = iccoa_nvdec_create(NULL);
    CHECK(sink.nv != NULL);

    iccoa_mpegts_t *ts = (iccoa_mpegts_t *)calloc(1, sizeof(*ts));
    CHECK(ts != NULL);
    iccoa_mpegts_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.on_video_bytes     = on_vid_bytes;
    cfg.on_video_flush_aud = on_vid_flush_aud;
    cfg.on_pmt_update      = on_pmt_upd;
    cfg.user               = &sink;
    cfg.idle_flush_ms      = 5u;
    CHECK(iccoa_mpegts_init(ts, &cfg) == 0);

    const uint16_t PMT_PID = 0x0100u;
    const uint16_t VID_PID = 0x0200u; /* Non-fallback PID to verify dynamic PMT lock! */
    const uint16_t AUD_PID = 0x0201u;

    /* Synthetic Annex-B H.264 access unit: SPS + PPS + IDR slice (split across 2 RTP packets!) */
    const uint8_t sps_nal[] = { 0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9, 0x40, 0x68 };
    const uint8_t pps_nal[] = { 0x68, 0xEB, 0xEC, 0xB2, 0x2C };
    const uint8_t idr_part1[] = { 0x65, 0x88, 0x84, 0x21, 0xA0, 0x11, 0x22, 0x33 };
    const uint8_t idr_part2[] = { 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB };

    /* PES header with PES_packet_length == 0 (unbounded video PES) + 5B PTS */
    uint8_t pes1[64];
    size_t p1 = 0;
    pes1[p1++] = 0x00; pes1[p1++] = 0x00; pes1[p1++] = 0x01; pes1[p1++] = 0xE0; /* Video stream_id */
    pes1[p1++] = 0x00; pes1[p1++] = 0x00; /* PES_packet_length == 0 !! */
    pes1[p1++] = 0x80; pes1[p1++] = 0x80; pes1[p1++] = 0x05; /* PTS present, hdr_data_len=5 */
    pes1[p1++] = 0x21; pes1[p1++] = 0x00; pes1[p1++] = 0x01; pes1[p1++] = 0x15; pes1[p1++] = 0xF1; /* PTS */
    /* Append StartCode + SPS + StartCode + first 2 bytes of PPS (split PPS across TS boundary!) */
    pes1[p1++] = 0; pes1[p1++] = 0; pes1[p1++] = 0; pes1[p1++] = 1;
    memcpy(pes1 + p1, sps_nal, sizeof(sps_nal)); p1 += sizeof(sps_nal);
    pes1[p1++] = 0; pes1[p1++] = 0; pes1[p1++] = 0; pes1[p1++] = 1;
    memcpy(pes1 + p1, pps_nal, 2u); p1 += 2u;

    uint8_t vid_chunk2[32];
    size_t p2 = 0;
    memcpy(vid_chunk2 + p2, pps_nal + 2u, sizeof(pps_nal) - 2u); p2 += sizeof(pps_nal) - 2u;
    vid_chunk2[p2++] = 0; vid_chunk2[p2++] = 0; vid_chunk2[p2++] = 0; vid_chunk2[p2++] = 1;
    memcpy(vid_chunk2 + p2, idr_part1, sizeof(idr_part1)); p2 += sizeof(idr_part1);

    /* RTP #1 (M=0): PAT + PMT + TS(VID PUSI=1) + TS(VID PUSI=0) */
    uint8_t ts_batch1[188 * 4];
    build_pat_ts(ts_batch1 + 0, PMT_PID);
    build_pmt_ts(ts_batch1 + 188, PMT_PID, VID_PID, AUD_PID);
    build_ts_pkt(ts_batch1 + 376, VID_PID, 1, 0, pes1, p1);
    build_ts_pkt(ts_batch1 + 564, VID_PID, 0, 1, vid_chunk2, p2);

    uint8_t rtp1[1024];
    size_t rtp1_len = wrap_rtp_tcp(rtp1, sizeof(rtp1), 100, 90000, 0 /* M=0 */, 0, ts_batch1, sizeof(ts_batch1));

    /* Feed RTP #1 in tiny 7-byte fragmented chunks to stress TCP framing & TS alignment! */
    for (size_t off = 0; off < rtp1_len; off += 7u) {
        size_t chunk = (off + 7u <= rtp1_len) ? 7u : (rtp1_len - off);
        CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp1 + off, chunk, 1000ULL) == 0);
    }

    /* CRITICAL ANTI-FREEZE ASSERTIONS:
     * 1. PAT & PMT locked custom PIDs 0x0200 / 0x0201
     * 2. Video bytes ALREADY streamed immediately (vid_cb_count == 2) BEFORE M=1 or next PUSI=1!
     * 3. NO AUD flush yet because M==0 and idle timeout hasn't elapsed! */
    CHECK(sink.pmt_cb_count == 1);
    CHECK(sink.pmt_vpid == VID_PID);
    CHECK(sink.pmt_apid == AUD_PID);
    CHECK(sink.vid_cb_count == 2);
    CHECK(sink.aud_flush_marker_cbs == 0);
    CHECK(sink.aud_flush_idle_cbs == 0);

    /* RTP #2 (M=1, with CSRC + Extension + Padding!): carries final IDR slice bytes */
    uint8_t ts_batch2[188];
    build_ts_pkt(ts_batch2, VID_PID, 0, 2, idr_part2, sizeof(idr_part2));
    uint8_t rtp2[512];
    size_t rtp2_len = wrap_rtp_tcp(rtp2, sizeof(rtp2), 101, 90000, 1 /* M=1 */, 1 /* CSRC+Ext+Pad */,
                                   ts_batch2, sizeof(ts_batch2));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp2, rtp2_len, 1001ULL) == 0);

    CHECK(sink.vid_cb_count == 3);
    CHECK(sink.aud_flush_marker_cbs == 1);
    CHECK(sink.aud_flush_idle_cbs == 0);

    /* Verify NvDec cached exact SPS and PPS even though PPS was split across two TS packets! */
    uint8_t got_sps[64], got_pps[64];
    size_t got_sps_len = iccoa_nvdec_get_cached_sps(sink.nv, got_sps, sizeof(got_sps));
    size_t got_pps_len = iccoa_nvdec_get_cached_pps(sink.nv, got_pps, sizeof(got_pps));
    CHECK(got_sps_len == sizeof(sps_nal));
    CHECK(memcmp(got_sps, sps_nal, sizeof(sps_nal)) == 0);
    CHECK(got_pps_len == sizeof(pps_nal));
    CHECK(memcmp(got_pps, pps_nal, sizeof(pps_nal)) == 0);

    iccoa_nvdec_stats_t nvs;
    iccoa_nvdec_get_stats(sink.nv, &nvs);
    CHECK(nvs.frames_decoded == 1);
    CHECK(nvs.frames_displayed == 1);
    CHECK(nvs.aud_flushes == 1);

    /* Verify SPS/PPS recovery re-injection works cleanly */
    CHECK(iccoa_nvdec_reinject_sps_pps(sink.nv) == 0);

    /* Test AUD suppression when frame already ends with 00 00 00 01 09 F0 */
    uint8_t pes_with_aud[32];
    size_t pa = 0;
    pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x01; pes_with_aud[pa++] = 0xE0;
    pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x80; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00;
    pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x01;
    pes_with_aud[pa++] = 0x41; pes_with_aud[pa++] = 0x9A; /* P-slice */
    pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x00; pes_with_aud[pa++] = 0x01;
    pes_with_aud[pa++] = 0x09; pes_with_aud[pa++] = 0xF0; /* Already has AUD! */

    uint8_t ts_aud[188], rtp3[512];
    build_ts_pkt(ts_aud, VID_PID, 1, 3, pes_with_aud, pa);
    size_t rtp3_len = wrap_rtp_tcp(rtp3, sizeof(rtp3), 102, 91500, 1 /* M=1 */, 0, ts_aud, sizeof(ts_aud));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp3, rtp3_len, 1016ULL) == 0);
    CHECK(sink.aud_flush_marker_cbs == 1); /* Still 1! Skipped redundant AUD */

    /* Test 5ms idle timeout flush when phone sends M=0 on a static frame */
    uint8_t pes_idle[24];
    size_t pi = 0;
    pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x01; pes_idle[pi++] = 0xE0;
    pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x80; pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x00;
    pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x00; pes_idle[pi++] = 0x01;
    pes_idle[pi++] = 0x41; pes_idle[pi++] = 0xBB; pes_idle[pi++] = 0xCC;

    uint8_t ts_idle[188], rtp4[512];
    build_ts_pkt(ts_idle, VID_PID, 1, 4, pes_idle, pi);
    size_t rtp4_len = wrap_rtp_tcp(rtp4, sizeof(rtp4), 103, 93000, 0 /* M=0 */, 0, ts_idle, sizeof(ts_idle));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp4, rtp4_len, 2000ULL) == 0);
    CHECK(iccoa_mpegts_check_idle_flush(ts, 2003ULL) == 0); /* 3ms < 5ms */
    CHECK(iccoa_mpegts_check_idle_flush(ts, 2005ULL) == 1); /* 5ms >= 5ms -> flush! */
    CHECK(iccoa_mpegts_check_idle_flush(ts, 2020ULL) == 0); /* Already flushed -> no duplicate */
    CHECK(sink.aud_flush_idle_cbs == 1);

    iccoa_mpegts_stats_t mts;
    iccoa_mpegts_get_stats(ts, &mts);
    CHECK(mts.pat_parsed == 1);
    CHECK(mts.pmt_parsed == 1);
    CHECK(mts.pmt_locked == 1);
    CHECK(mts.aud_flushes_marker == 1);
    CHECK(mts.aud_flushes_idle == 1);
    CHECK(mts.aud_skipped_already_present == 1);
    CHECK(mts.rtp_seq_gaps == 0);

    free(ts);
    iccoa_nvdec_destroy(sink.nv);
    g_tests_passed++;
    printf("  [PASS] PAT/PMT lock, streaming zero-freeze video, SPS/PPS split-cache, M==1 & 5ms idle AUD!\n");
}

/* ============================================================================
 * Test 2: Multi-Frame Concatenated ADTS Audio PES Splitter + Real FAAD2 Decode
 * ============================================================================ */

typedef struct {
    iccoa_audio_t *au;
    int            adts_cb_count;
    size_t         adts_lens[8];
} aud_test_sink_t;

static void on_adts_frame(void *u, const uint8_t *frame, size_t len, int64_t pts) {
    (void)pts;
    aud_test_sink_t *s = (aud_test_sink_t *)u;
    if (s->adts_cb_count < 8) s->adts_lens[s->adts_cb_count] = len;
    s->adts_cb_count++;
    int dec_frames = iccoa_audio_feed_wfd_adts(s->au, frame, len);
    /* Frame 1 in FAAD2 ADTS mode is the IMDCT overlap-add priming frame (0 samples, err=0);
     * subsequent frames decode 1024 stereo frames each. */
    if (s->adts_cb_count == 1) {
        CHECK(dec_frames == 0 || dec_frames == 1024);
    } else {
        CHECK(dec_frames == 1024);
    }
}

static void test_mpegts_multi_adts_pes_and_faad2_decode(void) {
    printf("[TEST 2] Multi-frame concatenated ADTS PES splitting + real FAAD2 2.11 48kHz stereo decode...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0; /* Synchronous pull in host test */
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);

    aud_test_sink_t asink;
    memset(&asink, 0, sizeof(asink));
    asink.au = au;

    iccoa_mpegts_t *ts = (iccoa_mpegts_t *)calloc(1, sizeof(*ts));
    CHECK(ts != NULL);
    iccoa_mpegts_config_t mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.on_audio_adts_frame = on_adts_frame;
    mcfg.user = &asink;
    CHECK(iccoa_mpegts_init(ts, &mcfg) == 0);

    /* Build 4 distinct real 48kHz stereo ADTS AAC-LC frames (varying sizes: 1 prime + 3 PCM frames) */
    uint8_t f0[64], f1[64], f2[64], f3[64];
    size_t l0 = build_valid_adts_aac_48k_stereo(f0, sizeof(f0), 176, 0x10u /* (1,0,0,0) */, 0);
    size_t l1 = build_valid_adts_aac_48k_stereo(f1, sizeof(f1), 180, 0x13u /* (0,1,0,0) */, 3);
    size_t l2 = build_valid_adts_aac_48k_stereo(f2, sizeof(f2), 184, 0x16u /* (0,0,1,0) */, 7);
    size_t l3 = build_valid_adts_aac_48k_stereo(f3, sizeof(f3), 188, 0x15u /* (0,0,0,1) */, 11);
    CHECK(l0 != l1 && l1 != l2 && l2 != l3);

    /* Pack all 4 ADTS frames back-to-back into ONE single audio PES packet on fallback PID 0x1100! */
    uint8_t pes[512];
    size_t payload_total = l0 + l1 + l2 + l3;
    size_t pes_len_field = 3u + 5u + payload_total; /* flags(3) + PTS(5) + 4 ADTS frames */
    size_t o = 0;
    pes[o++] = 0x00; pes[o++] = 0x00; pes[o++] = 0x01; pes[o++] = 0xC0; /* Audio stream_id */
    pes[o++] = (uint8_t)((pes_len_field >> 8) & 0xFFu);
    pes[o++] = (uint8_t)(pes_len_field & 0xFFu);
    pes[o++] = 0x80; pes[o++] = 0x80; pes[o++] = 0x05;
    pes[o++] = 0x21; pes[o++] = 0x00; pes[o++] = 0x01; pes[o++] = 0x00; pes[o++] = 0x01;
    memcpy(pes + o, f0, l0); o += l0;
    memcpy(pes + o, f1, l1); o += l1;
    memcpy(pes + o, f2, l2); o += l2;
    memcpy(pes + o, f3, l3); o += l3;

    /* Split that single audio PES across two 188B TS packets (mid-frame split!) */
    size_t split = 35u;
    uint8_t ts_pkts[188 * 2];
    build_ts_pkt(ts_pkts + 0,   ICCOA_TS_FALLBACK_AUDIO_PID, 1, 0, pes, split);
    build_ts_pkt(ts_pkts + 188, ICCOA_TS_FALLBACK_AUDIO_PID, 0, 1, pes + split, o - split);

    uint8_t rtp[512];
    size_t rtp_len = wrap_rtp_tcp(rtp, sizeof(rtp), 1, 48000, 1, 0, ts_pkts, sizeof(ts_pkts));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp, rtp_len, 500ULL) == 0);

    /* Assert all 4 frames were cleanly split by 7B ADTS header and decoded by FAAD2 with 0 errors! */
    CHECK(asink.adts_cb_count == 4);
    CHECK(asink.adts_lens[0] == l0);
    CHECK(asink.adts_lens[1] == l1);
    CHECK(asink.adts_lens[2] == l2);
    CHECK(asink.adts_lens[3] == l3);

    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.aac_frames_decoded == 3); /* 3 PCM-producing frames after 1 priming frame */
    CHECK(ast.aac_decode_errors == 0);
    CHECK(ast.aac_sample_rate == 48000);
    CHECK(ast.aac_channels == 2);
    CHECK(ast.music_buffered_frames == 3072u);

    /* Pull all 3072 stereo frames and verify real non-zero decoded PCM waveform energy! */
    int16_t pcm[3072 * 2];
    CHECK(iccoa_audio_mixer_pull(au, pcm, 3072u) == 3072u);
    int32_t peak = 0;
    for (size_t i = 0; i < 3072u * 2u; i++) {
        int32_t a = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (a > peak) peak = a;
    }
    printf("  [INFO] FAAD2 decoded 4 concatenated ADTS frames (%zu+%zu+%zu+%zuB) -> 3072 stereo frames, peak=%d\n",
           l0, l1, l2, l3, (int)peak);
    CHECK(peak > 100);

    free(ts);
    iccoa_audio_destroy(au);
    g_tests_passed++;
    printf("  [PASS] Multi-frame ADTS PES split 4/4 + real FAAD2 48kHz stereo decode verified!\n");
}

/* ============================================================================
 * Test 3: Software Mixer (16k->48k Resample, 0.25x Ducking, Saturation, Drift, HFP, MIC3)
 * ============================================================================ */

static void test_audio_mixer_resample_ducking_saturation_and_drift(void) {
    printf("[TEST 3] Software mixer: 16k->48k resample, 0.25x ducking, saturation, >160ms drift trim, HFP & MIC3...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);

    /* 3a. 16kHz mono Bixby PCM -> 48kHz stereo upmix + 3x resample */
    int16_t bixby_16k[320];
    for (int i = 0; i < 320; i++) bixby_16k[i] = 4000;
    int pushed = iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_AI_ASSISTANT, 16000, 1, bixby_16k, 320u);
    CHECK(pushed == 960); /* 20ms @ 16kHz -> exact 960 frames @ 48kHz */

    int16_t out[960 * 2];
    CHECK(iccoa_audio_mixer_pull(au, out, 960u) == 960u);
    for (int i = 2; i < 958; i++) {
        CHECK(out[i * 2] == 4000 && out[i * 2 + 1] == 4000);
    }
    iccoa_audio_flush(au);

    /* 3b. Exact 0.25x ducking during Navigation TTS */
    int16_t music_48k[480 * 2];
    int16_t tts_48k[480 * 2];
    for (int i = 0; i < 480 * 2; i++) {
        music_48k[i] = 20000;
        tts_48k[i]   = 10000;
    }
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, music_48k, 480u) == 480);
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_TTS, 48000, 2, tts_48k, 480u) == 480);
    CHECK(iccoa_audio_mixer_pull(au, out, 480u) == 480u);
    for (int i = 0; i < 480 * 2; i++) {
        /* 20000 * 0.25 + 10000 = 5000 + 10000 = 15000 */
        CHECK(out[i] == 15000);
    }
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.overlay_ducking_active == 1);
    CHECK(ast.ducked_frames >= 480u);

    /* 3c. int32 saturation clamping (positive & negative overflow protection) */
    for (int i = 0; i < 480 * 2; i++) {
        music_48k[i] = (i & 1) ? -30000 : 30000;
        tts_48k[i]   = (i & 1) ? -30000 : 30000;
    }
    iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, music_48k, 480u);
    iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_TTS, 48000, 2, tts_48k, 480u);
    iccoa_audio_mixer_pull(au, out, 480u);
    for (int i = 0; i < 480; i++) {
        /* +30000*0.25 + 30000 = +37500 -> clamped +32767; -37500 -> clamped -32768 */
        CHECK(out[i * 2] == 32767);
        CHECK(out[i * 2 + 1] == -32768);
    }
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.clipped_samples >= 960u);

    /* 3d. Anti-drift >220ms smooth 1-frame trim (v2.0.10 wired HIGH_WM=10560) */
    iccoa_audio_flush(au);
    int16_t chunk480[480 * 2];
    for (int i = 0; i < 480 * 2; i++) chunk480[i] = 1200;
    /* Push 240ms (24 x 10ms = 11520 frames > 10560 high watermark) */
    for (int k = 0; k < 24; k++) {
        iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, chunk480, 480u);
    }
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.music_buffered_frames == 11520u);
    uint64_t trims_before = ast.drift_trims;
    /* Pull 480 frames -> because used > 10560, 1 extra frame is smoothly trimmed (11520 - 481 = 11039) */
    iccoa_audio_mixer_pull(au, out, 480u);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.drift_trims == trims_before + 1u);
    CHECK(ast.music_buffered_frames == 11520u - 481u);

    /* 3e. MIC3 active playback suppression */
    CHECK(iccoa_audio_mic_start(au, 16000, 1, NULL, NULL) == 0);
    CHECK(iccoa_audio_is_mic_active(au) == true);
    iccoa_audio_mixer_pull(au, out, 480u);
    for (int i = 0; i < 480 * 2; i++) CHECK(out[i] == 0); /* Muted during MIC3 capture */
    iccoa_audio_mic_stop(au);
    CHECK(iccoa_audio_is_mic_active(au) == false);

    /* 3f. Cellular HFP call backoff & auto-resume */
    iccoa_audio_set_phone_call_active(au, true);
    CHECK(iccoa_audio_is_phone_call_active(au) == true);
    /* Incoming media dropped during HFP call */
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, chunk480, 480u) == 0);
    iccoa_audio_mixer_pull(au, out, 480u);
    for (int i = 0; i < 480 * 2; i++) CHECK(out[i] == 0);

    iccoa_audio_set_phone_call_active(au, false);
    CHECK(iccoa_audio_is_phone_call_active(au) == false);
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, chunk480, 480u) == 480);
    iccoa_audio_mixer_pull(au, out, 480u);
    CHECK(out[0] == 1200 && out[1] == 1200);

    iccoa_audio_destroy(au);
    g_tests_passed++;
    printf("  [PASS] 16k->48k resample, exact 0.25x ducking, int32 clamp, >160ms trim, MIC3 & HFP backoff!\n");
}

/* ============================================================================
 * Test 4: Vehicle Status JSON, 24B UDP Touch/Key Dispatch & HUD CarPlay Interlock
 * ============================================================================ */

typedef struct {
    int touch_cnt;
    int view_cnt;
    int view_w, view_h;
    int key_cnt;
    int last_key_action, last_keycode, last_key_src, last_key_ms;
    int dock_hide_cnt;
    int power_off_cnt;
} veh_cb_sink_t;

static void on_v_touch(void *u, const iccoa_udp_pkt_t *p) { (void)p; ((veh_cb_sink_t *)u)->touch_cnt++; }
static void on_v_view(void *u, int vs, int x, int y, int w, int h) {
    (void)vs; (void)x; (void)y;
    veh_cb_sink_t *s = (veh_cb_sink_t *)u;
    s->view_cnt++; s->view_w = w; s->view_h = h;
}
static void on_v_power(void *u, bool off, int r, int raw) {
    (void)r; (void)raw;
    if (off) ((veh_cb_sink_t *)u)->power_off_cnt++;
}
static void on_v_dock(void *u) { ((veh_cb_sink_t *)u)->dock_hide_cnt++; }
static void on_v_key(void *u, int act, int kc, int src, int ms, int raw) {
    (void)raw;
    veh_cb_sink_t *s = (veh_cb_sink_t *)u;
    s->key_cnt++;
    s->last_key_action = act;
    s->last_keycode    = kc;
    s->last_key_src    = src;
    s->last_key_ms     = ms;
}

static void pack_udp24(uint8_t raw[24], int32_t type, int32_t g1, int32_t rx, int32_t ry, int16_t p1, int16_t p2) {
    uint32_t m = ICCOA_VEHICLE_UDP_MAGIC;
    memcpy(raw + 0,  &m,    4);
    memcpy(raw + 4,  &type, 4);
    memcpy(raw + 8,  &g1,   4);
    memcpy(raw + 12, &rx,   4);
    memcpy(raw + 16, &ry,   4);
    memcpy(raw + 20, &p1,   2);
    memcpy(raw + 22, &p2,   2);
}

static void test_vehicle_status_udp_and_hud_interlock(void) {
    printf("[TEST 4] Vehicle :6030/status JSON, 24B UDP touch/key/RAW2, and HUD cluster_cp.state CarPlay interlock...\n");

    /* 4a. Parse realistic VWTouaregPlus :6030/status JSON */
    const char *sample_json =
        "{\"version\":\"1.5\",\"effectiveNight\":true,"
        "\"vehicle\":{\"gear\":\"D\",\"gearMode\":4,\"speedKmh\":84.5,\"reverseGear\":false,\"standstill\":false},"
        "\"oemOverride\":{\"active\":false},"
        "\"audioFocus\":{\"activeConn\":167,\"activeEntConn\":167}}";
    iccoa_vehicle_status_t vst;
    CHECK(iccoa_vehicle_parse_status_json(sample_json, &vst) == 0);
    CHECK(vst.valid == 1);
    CHECK(vst.effective_night == 1);
    CHECK(fabs(vst.speed_kmh - 84.5) < 0.01);
    CHECK(vst.gear_mode == 4);
    CHECK(vst.iccoa_gear == ICCOA_VEH_GEAR_DRIVE);
    CHECK(vst.reverse_gear == 0);
    CHECK(vst.carplay_active == 0);

    const char *cp_json =
        "{\"effectiveNight\":false,\"vehicle\":{\"gear\":\"R\",\"gearMode\":2,\"speedKmh\":3.0,\"reverseGear\":true},"
        "\"btMedia\":{\"carPlayYield\":true},"
        "\"audioFocus\":{\"activeConn\":162,\"activeEntConn\":162}}";
    CHECK(iccoa_vehicle_parse_status_json(cp_json, &vst) == 0);
    CHECK(vst.effective_night == 0);
    CHECK(vst.iccoa_gear == ICCOA_VEH_GEAR_REVERSE);
    CHECK(vst.active_ent_conn == 162);
    CHECK(vst.carplay_active == 0); /* v1.2 P0-3: sticky activeEntConn==162 & carPlayYield MUST NOT false-trigger! */

    const char *cp_sess_json =
        "{\"effectiveNight\":false,\"vehicle\":{\"gear\":\"P\",\"gearMode\":1,\"speedKmh\":0.0,\"reverseGear\":false},"
        "\"audioFocus\":{\"activeConn\":162,\"activeEntConn\":162,\"carPlaySessionActive\":true}}";
    CHECK(iccoa_vehicle_parse_status_json(cp_sess_json, &vst) == 0);
    CHECK(vst.carplay_active == 1); /* Plus v2.8.2+ authoritative carPlaySessionActive=true */

    /* 4b. 24B UDP decode, dispatch & RAW2 dual-finger geometry */
    const char *test_hud_path = "test_cluster_cp.state";
    const char *test_br_path  = "test_bridge.state";
    remove(test_hud_path);
    remove(test_br_path);

    veh_cb_sink_t vsink;
    memset(&vsink, 0, sizeof(vsink));
    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.hud_state_path    = test_hud_path;
    vcfg.bridge_state_path = test_br_path;
    vcfg.on_touch          = on_v_touch;
    vcfg.on_view_rect      = on_v_view;
    vcfg.on_power          = on_v_power;
    vcfg.on_dock_hide      = on_v_dock;
    vcfg.on_key_event      = on_v_key;
    vcfg.user              = &vsink;

    iccoa_vehicle_t *veh = iccoa_vehicle_create(&vcfg);
    CHECK(veh != NULL);

    uint8_t raw24[24];
    iccoa_udp_pkt_t pkt;

    /* Steering wheel short-press Bixby voice key (-105) */
    pack_udp24(raw24, ICCOA_UDP_TYPE_KEY_EVENT, ICCOA_KEY_ACTION_CLICK, 0x1FAB, ICCOA_KEY_SRC_KEYPANEL, 210, 1);
    CHECK(iccoa_vehicle_decode_udp_pkt(raw24, &pkt) == 0);
    iccoa_vehicle_dispatch_udp_pkt(veh, &pkt);
    CHECK(vsink.key_cnt == 1 && vsink.last_keycode == 0x1FAB && vsink.last_key_ms == 210);

    /* VIEW_RECT micro-frame (<200px) must be filtered out; valid 1672x748 must pass */
    pack_udp24(raw24, ICCOA_UDP_TYPE_VIEW_RECT, ICCOA_VIEW_BIGTILE, 240, 80, 120, 748);
    CHECK(iccoa_vehicle_decode_udp_pkt(raw24, &pkt) == 0);
    iccoa_vehicle_dispatch_udp_pkt(veh, &pkt);
    CHECK(vsink.view_cnt == 0);

    pack_udp24(raw24, ICCOA_UDP_TYPE_VIEW_RECT, ICCOA_VIEW_FULLSCREEN, 240, 80, 1672, 748);
    CHECK(iccoa_vehicle_decode_udp_pkt(raw24, &pkt) == 0);
    iccoa_vehicle_dispatch_udp_pkt(veh, &pkt);
    CHECK(vsink.view_cnt == 1 && vsink.view_w == 1672 && vsink.view_h == 748);

    /* RAW2 dual-finger expansion around (800, 360), dist=20*8.08=161.6px, azimuth=90 deg (horizontal) */
    int x0, y0, x1, y1;
    iccoa_vehicle_expand_raw2(800, 360, 20, 90, 1672, 748, ICCOA_VEHICLE_RAW2_DIST_SCALE, &x0, &y0, &x1, &y1);
    CHECK(x0 > 875 && x0 < 885 && y0 == 360);
    CHECK(x1 > 715 && x1 < 725 && y1 == 360);

    /* 4c. HUD operation & distance mapping */
    CHECK(iccoa_hud_parse_distance_meters("350", "\xE7\xB1\xB3") == 350u);             /* 350 米 */
    CHECK(iccoa_hud_parse_distance_meters("1.2", "\xE5\x85\xAC\xE9\x87\x8C") == 1200u); /* 1.2 公里 */
    CHECK(iccoa_hud_parse_distance_meters("2.5km", NULL) == 2500u);

    uint32_t mt = 0, jt = 0;
    iccoa_hud_map_operation("\xE7\x8E\xAF\xE5\xB2\x9B\xE7\xAC\xAC" "2" "\xE5\x87\xBA\xE5\x8F\xA3", NULL, &mt, &jt);
    CHECK(mt == 29u && jt == 1u); /* MT_ROUNDABOUT_EXIT_2 + JUNCTION_ROUNDABOUT */
    iccoa_hud_map_operation("\xE5\x89\x8D\xE6\x96\xB9\xE6\x8E\x89\xE5\xA4\xB4", NULL, &mt, &jt);
    CHECK(mt == 4u && jt == 0u);  /* MT_U_TURN */

    /* 4d. Write ICCOA HUD navigation state & verify VWClusterNav_v6 format */
    iccoa_hud_nav_t nav;
    memset(&nav, 0, sizeof(nav));
    nav.is_navigating = true;
    nav.operation     = "\xE5\xB7\xA6\xE8\xBD\xAC"; /* 左转 */
    nav.distance      = "350";
    nav.distance_unit = "m";
    nav.where         = "\xE5\xBB\xBA\xE5\x9B\xBD\xE9\x97\xA8\xE5\xA4\x96\xE5\xA4\xA7\xE8\xA1\x97"; /* 建国门外大街 */
    nav.title1        = "\xE4\xB8\x9C\xE4\xB8\x89\xE7\x8E\xAF"; /* 东三环 */
    nav.title2        = "\xE5\x9B\xBD\xE8\xB4\xB8\xE6\xA1\xA5"; /* 国贸桥 */

    CHECK(iccoa_hud_update_nav(veh, &nav) == ICCOA_HUD_WRITTEN);
    FILE *f = fopen(test_hud_path, "rb");
    CHECK(f != NULL);
    char fbuf[2048];
    size_t fn = fread(fbuf, 1, sizeof(fbuf) - 1u, f);
    fclose(f);
    fbuf[fn] = '\0';

    CHECK(strstr(fbuf, "@cluster_cp\n") != NULL);
    CHECK(strstr(fbuf, "session_active:b:true\n") != NULL);
    CHECK(strstr(fbuf, "route_state:n:1\n") != NULL);
    CHECK(strstr(fbuf, "source_name:s:ICCOA CarLink\n") != NULL);
    CHECK(strstr(fbuf, "source_supports_rg:n:1\n") != NULL);
    CHECK(strstr(fbuf, "dist_to_maneuver:n:350\n") != NULL);
    CHECK(strstr(fbuf, "slot_0_type:n:1\n") != NULL); /* MT_LEFT_TURN */
    CHECK(strstr(fbuf, "slot_0_road:s:\xE5\xBB\xBA\xE5\x9B\xBD\xE9\x97\xA8\xE5\xA4\x96\xE5\xA4\xA7\xE8\xA1\x97\n") != NULL);
    CHECK(strstr(fbuf, "slot_count:n:1\n") != NULL);
    CHECK(strstr(fbuf, "current_slot:n:0\n") != NULL);
    CHECK(strchr(fbuf, '\r') == NULL); /* Pure LF for QNX VWClusterNav! */

    /* 4e. STRICT CARPLAY INTERLOCK: simulate active CarPlay owning cluster_cp.state */
    f = fopen(test_hud_path, "wb");
    CHECK(f != NULL);
    const char *cp_state = "@cluster_cp\nsession_active:b:true\nroute_state:n:1\nsource_name:s:Apple Maps\ncurrent_slot:n:0\n";
    fwrite(cp_state, 1, strlen(cp_state), f);
    fclose(f);

    /* v1.7: Fresh (<=15s) foreign cluster_cp.state signals active CarPlay;
     * stale (>15s) foreign cluster_cp.state protects HUD writes ONLY without locking out projection! */
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);
    CHECK(iccoa_hud_update_nav(veh, &nav) == ICCOA_HUD_SKIPPED_CARPLAY);
    {
        time_t old_t = time(NULL) - 60;
#ifdef _WIN32
        struct _utimbuf ub; ub.actime = old_t; ub.modtime = old_t;
        CHECK(_utime(test_hud_path, &ub) == 0);
#else
        struct utimbuf ub; ub.actime = old_t; ub.modtime = old_t;
        CHECK(utime(test_hud_path, &ub) == 0);
#endif
    }
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);
    CHECK(iccoa_hud_update_nav(veh, &nav) == ICCOA_HUD_SKIPPED_CARPLAY);

    /* Confirm CarPlay file was NOT overwritten! */
    f = fopen(test_hud_path, "rb");
    CHECK(f != NULL);
    fn = fread(fbuf, 1, sizeof(fbuf) - 1u, f);
    fclose(f);
    fbuf[fn] = '\0';
    CHECK(strstr(fbuf, "source_name:s:Apple Maps") != NULL);

    /* Confirm clear also respects CarPlay interlock */
    CHECK(iccoa_hud_clear(veh) == ICCOA_HUD_SKIPPED_CARPLAY);

    /* Once CarPlay ends (session_active:b:false), ICCOA can write and cleanly clear again */
    f = fopen(test_hud_path, "wb");
    CHECK(f != NULL);
    const char *cp_idle = "@cluster_cp\nsession_active:b:false\nroute_state:n:0\nsource_name:s:Apple Maps\ncurrent_slot:n:-1\n";
    fwrite(cp_idle, 1, strlen(cp_idle), f);
    fclose(f);

    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);
    CHECK(iccoa_hud_update_nav(veh, &nav) == ICCOA_HUD_WRITTEN);
    CHECK(iccoa_hud_clear(veh) == ICCOA_HUD_WRITTEN);

    f = fopen(test_hud_path, "rb");
    CHECK(f != NULL);
    fn = fread(fbuf, 1, sizeof(fbuf) - 1u, f);
    fclose(f);
    fbuf[fn] = '\0';
    CHECK(strstr(fbuf, "session_active:b:false\n") != NULL);
    CHECK(strstr(fbuf, "current_slot:n:-1\n") != NULL);

    iccoa_vehicle_stats_t vstats;
    iccoa_vehicle_get_stats(veh, &vstats);
    CHECK(vstats.hud_writes == 3);
    CHECK(vstats.hud_skips_carplay == 3);

    /* v2.0.14 regression (Issue #2): empty NotifyNavigationInfo(nav=1) MUST NOT fabricate
     * a bogus slot_0_type=5 (MT_FOLLOW_ROAD straight arrow) on the HUD! */
    iccoa_hud_nav_t empty_nav;
    memset(&empty_nav, 0, sizeof(empty_nav));
    empty_nav.is_navigating = true;
    CHECK(iccoa_hud_update_nav(veh, &empty_nav) == ICCOA_HUD_WRITTEN);
    f = fopen(test_hud_path, "rb");
    CHECK(f != NULL);
    fn = fread(fbuf, 1, sizeof(fbuf) - 1u, f);
    fclose(f);
    fbuf[fn] = '\0';
    CHECK(strstr(fbuf, "session_active:b:false\n") != NULL);
    CHECK(strstr(fbuf, "slot_count:n:0\n") != NULL);
    CHECK(strstr(fbuf, "current_slot:n:-1\n") != NULL);
    CHECK(strstr(fbuf, "slot_0_type:") == NULL);

    /* v2.0.16 regression (Issue #2): Baidu Maps operation aliases, fallback to title1/where,
     * and road-name false-positive guard ("左家桥路" must NOT map to left turn!) */
    bool matched = false;
    mt = 0u; jt = 0u;
    CHECK(iccoa_hud_map_operation_ex("\xE5\x90\x91\xE5\xB7\xA6\xE8\xBD\xAC", NULL, NULL, &mt, &jt, &matched) == 0); /* 向左转 */
    CHECK(matched == true && mt == 1u);
    CHECK(iccoa_hud_map_operation_ex("\xE5\x81\x8F\xE5\x8F\xB3\xE8\xA1\x8C\xE9\xA9\xB6", NULL, NULL, &mt, &jt, &matched) == 0); /* 偏右行驶 */
    CHECK(matched == true && mt == 50u);
    CHECK(iccoa_hud_map_operation_ex("\xE4\xB8\x8B\xE5\x8C\x9D\xE9\x81\x93", NULL, NULL, &mt, &jt, &matched) == 0); /* 下匝道 */
    CHECK(matched == true && mt == 8u);
    CHECK(iccoa_hud_map_operation_ex("\xE8\xBD\xAC\xE7\x9B\x98", NULL, NULL, &mt, &jt, &matched) == 0); /* 转盘 */
    CHECK(matched == true && mt == 6u && jt == 1u);
    CHECK(iccoa_hud_map_operation_ex("unknown_op", "\xE5\x8F\xB3\xE8\xBD\xAC", NULL, &mt, &jt, &matched) == 0); /* fallback title1: 右转 */
    CHECK(matched == true && mt == 2u);
    CHECK(iccoa_hud_map_operation_ex("", "", "\xE5\xB7\xA6\xE5\xAE\xB6\xE6\xA1\xA5\xE8\xB7\xAF", &mt, &jt, &matched) == 0); /* road: 左家桥路 */
    CHECK(matched == false && mt == 5u);
    CHECK(iccoa_hud_map_operation_ex("", "", "\xE5\x89\x8D\xE6\x96\xB9\xE5\xB7\xA6\xE8\xBD\xAC\xE8\xBF\x9B\xE5\x85\xA5\xE4\xB8\xBB\xE8\xB7\xAF", &mt, &jt, &matched) == 0); /* 前方左转进入主路 */
    CHECK(matched == true && mt == 1u);

    iccoa_vehicle_destroy(veh);
    remove(test_hud_path);
    remove(test_br_path);
    g_tests_passed++;
    printf("  [PASS] Status JSON, 24B UDP touch/key/RAW2, VWClusterNav_v6 HUD & strict CarPlay interlock!\n");
}

/* ============================================================================
 * Test 5: v1.3 AV Pipeline Regressions (Audio RTP M=1 Guard, No-Zero-Pad Pull,
 *         FAAD2 Flush/Reconnect, NvDec dst_rect, RAW2 Nearest-Neighbor 180 deg)
 * ============================================================================ */

static void test_v13_av_pipeline_regressions(void) {
    printf("[TEST 5] v1.3 AV regressions: audio M=1 guard, avail=64 no-pad pull, FAAD2 flush reconnect, RAW2 180-deg anti-swap...\n");

    /* 5a. Audio RTP M=1 MUST NOT trigger premature video AUD flush! */
    vid_test_sink_t vsink;
    memset(&vsink, 0, sizeof(vsink));
    vsink.nv = iccoa_nvdec_create(NULL);
    CHECK(vsink.nv != NULL);

    /* NvDec dst_rect: false before claim, true with valid rect after claim */
    int dx = -1, dy = -1, dw = -1, dh = -1;
    CHECK(iccoa_nvdec_get_dst_rect(vsink.nv, &dx, &dy, &dw, &dh) == false);
    CHECK(iccoa_nvdec_claim(vsink.nv) == 0);
    CHECK(iccoa_nvdec_get_dst_rect(vsink.nv, &dx, &dy, &dw, &dh) == true);
    CHECK(dw > 0 && dh > 0);

    iccoa_mpegts_t *ts = (iccoa_mpegts_t *)calloc(1, sizeof(*ts));
    CHECK(ts != NULL);
    iccoa_mpegts_config_t mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.on_video_bytes     = on_vid_bytes;
    mcfg.on_video_flush_aud = on_vid_flush_aud;
    mcfg.on_pmt_update      = on_pmt_upd;
    mcfg.user               = &vsink;
    mcfg.idle_flush_ms      = 5u;
    CHECK(iccoa_mpegts_init(ts, &mcfg) == 0);

    const uint16_t PMT_PID = 0x0100u;
    const uint16_t VID_PID = 0x0200u;
    const uint16_t AUD_PID = 0x0201u;

    /* RTP #1 (M=0): PAT + PMT + partial video IDR slice (leaves vid_au_dirty=1) */
    uint8_t vpes[32];
    size_t vp = 0;
    vpes[vp++] = 0x00; vpes[vp++] = 0x00; vpes[vp++] = 0x01; vpes[vp++] = 0xE0;
    vpes[vp++] = 0x00; vpes[vp++] = 0x00; vpes[vp++] = 0x80; vpes[vp++] = 0x00; vpes[vp++] = 0x00;
    vpes[vp++] = 0x00; vpes[vp++] = 0x00; vpes[vp++] = 0x00; vpes[vp++] = 0x01;
    vpes[vp++] = 0x65; vpes[vp++] = 0x88; vpes[vp++] = 0x84;

    uint8_t ts_v1[188 * 3];
    build_pat_ts(ts_v1 + 0, PMT_PID);
    build_pmt_ts(ts_v1 + 188, PMT_PID, VID_PID, AUD_PID);
    build_ts_pkt(ts_v1 + 376, VID_PID, 1, 0, vpes, vp);
    uint8_t rtp_buf[1024];
    size_t rlen = wrap_rtp_tcp(rtp_buf, sizeof(rtp_buf), 1, 90000, 0 /* M=0 */, 0, ts_v1, sizeof(ts_v1));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp_buf, rlen, 1000ULL) == 0);
    CHECK(vsink.vid_cb_count == 1 && vsink.aud_flush_marker_cbs == 0);

    /* RTP #2 (M=1, AUDIO ONLY on AUD_PID!): MUST NOT flush video AUD! */
    uint8_t aframe[64];
    size_t alen = build_valid_adts_aac_48k_stereo(aframe, sizeof(aframe), 170, 0x10u, 0);
    uint8_t apes[96];
    size_t ap = 0;
    size_t apes_len = 3u + alen;
    apes[ap++] = 0x00; apes[ap++] = 0x00; apes[ap++] = 0x01; apes[ap++] = 0xC0;
    apes[ap++] = (uint8_t)((apes_len >> 8) & 0xFFu);
    apes[ap++] = (uint8_t)(apes_len & 0xFFu);
    apes[ap++] = 0x80; apes[ap++] = 0x00; apes[ap++] = 0x00;
    memcpy(apes + ap, aframe, alen); ap += alen;

    uint8_t ts_a[188];
    build_ts_pkt(ts_a, AUD_PID, 1, 0, apes, ap);
    rlen = wrap_rtp_tcp(rtp_buf, sizeof(rtp_buf), 2, 91000, 1 /* M=1 on audio! */, 0, ts_a, sizeof(ts_a));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp_buf, rlen, 1001ULL) == 0);
    CHECK(vsink.aud_flush_marker_cbs == 0); /* STRICT v1.3 P1-7: audio M=1 MUST NOT prematurely flush video! */

    /* RTP #3 (M=1, VIDEO tail): NOW video AUD flush fires exactly once */
    uint8_t vtail[4] = { 0x11, 0x22, 0x33, 0x44 };
    uint8_t ts_v2[188];
    build_ts_pkt(ts_v2, VID_PID, 0, 1, vtail, sizeof(vtail));
    rlen = wrap_rtp_tcp(rtp_buf, sizeof(rtp_buf), 3, 90000, 1 /* M=1 on video! */, 0, ts_v2, sizeof(ts_v2));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp_buf, rlen, 1002ULL) == 0);
    CHECK(vsink.aud_flush_marker_cbs == 1);

    free(ts);
    iccoa_nvdec_destroy(vsink.nv);

    /* 5b. Audio P0-4 tail pull frame calculation (NEVER zero-pad avail=64 to 960!) */
    CHECK(iccoa_audio_calc_pull_frames(0u,    false) == 0u);
    CHECK(iccoa_audio_calc_pull_frames(0u,    true)  == 0u);
    CHECK(iccoa_audio_calc_pull_frames(64u,   false) == 0u);   /* wait for next AAC frame! */
    CHECK(iccoa_audio_calc_pull_frames(64u,   true)  == 64u);  /* drain exact 64 tail frames, NEVER 960! */
    CHECK(iccoa_audio_calc_pull_frames(959u,  true)  == 959u);
    CHECK(iccoa_audio_calc_pull_frames(960u,  false) == 960u);
    CHECK(iccoa_audio_calc_pull_frames(1024u, false) == 960u);
    CHECK(iccoa_audio_calc_pull_frames(1024u, true)  == 960u);

    /* 5c. Audio P0-5/P0-6: default conn=0 -> active_conn=167, focus_reacquire safe,
     *     and repeated iccoa_audio_flush() cleanly resets FAAD2 for reconnect re-decoding! */
    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.dsi_conn_id  = 0; /* auto fallback chain */
    acfg.start_worker = 0;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    CHECK(iccoa_audio_get_active_conn(au) == ICCOA_AUDIO_DEFAULT_CONN);
    iccoa_audio_focus_reacquire(au, 160);
    iccoa_audio_focus_reacquire(au, ICCOA_AUDIO_DEFAULT_CONN);

    uint8_t adts_frames[4][64];
    size_t  adts_lens[4];
    adts_lens[0] = build_valid_adts_aac_48k_stereo(adts_frames[0], 64, 176, 0x10u, 0);
    adts_lens[1] = build_valid_adts_aac_48k_stereo(adts_frames[1], 64, 180, 0x13u, 2);
    adts_lens[2] = build_valid_adts_aac_48k_stereo(adts_frames[2], 64, 184, 0x16u, 5);
    adts_lens[3] = build_valid_adts_aac_48k_stereo(adts_frames[3], 64, 188, 0x15u, 8);

    for (int round = 0; round < 3; round++) {
        for (int f = 0; f < 4; f++) {
            int rc = iccoa_audio_feed_wfd_adts(au, adts_frames[f], adts_lens[f]);
            if (f == 0) CHECK(rc == 0 || rc == 1024);
            else        CHECK(rc == 1024);
        }
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.aac_decode_errors == 0u);
        CHECK(ast.music_buffered_frames == 3072u);

        int16_t pcm[1024 * 2];
        CHECK(iccoa_audio_mixer_pull(au, pcm, 1024u) == 1024u);
        int32_t peak = 0;
        for (size_t i = 0; i < 1024u * 2u; i++) {
            int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
            if (v > peak) peak = v;
        }
        CHECK(peak > 100);

        /* Flush resets FAAD2 handles & rings cleanly for next reconnect round */
        iccoa_audio_flush(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.music_buffered_frames == 0u);
    }
    iccoa_audio_destroy(au);

    /* 5d. RAW2 dual-finger nearest-neighbor matching across 180-deg wraparound (P1-8) */
    iccoa_vehicle_reset_raw2_track();
    int x0a = 0, y0a = 0, x1a = 0, y1a = 0;
    int x0b = 0, y0b = 0, x1b = 0, y1b = 0;
    int x0c = 0, y0c = 0, x1c = 0, y1c = 0;
    iccoa_vehicle_expand_raw2(800, 360, 20, 175, 1672, 748, ICCOA_VEHICLE_RAW2_DIST_SCALE,
                              &x0a, &y0a, &x1a, &y1a);
    /* Rotate +10 deg past 180 -> Touareg azimuth wraps 185 deg -> 5 deg */
    iccoa_vehicle_expand_raw2(800, 360, 20, 5, 1672, 748, ICCOA_VEHICLE_RAW2_DIST_SCALE,
                              &x0b, &y0b, &x1b, &y1b);
    /* Finger 0 and Finger 1 MUST stay continuous (delta < 35px, NOT swapped by ~160px!) */
    CHECK(abs(x0b - x0a) < 35 && abs(y0b - y0a) < 35);
    CHECK(abs(x1b - x1a) < 35 && abs(y1b - y1a) < 35);

    /* Rotate back across 0 -> 175 deg: still continuous */
    iccoa_vehicle_expand_raw2(800, 360, 20, 175, 1672, 748, ICCOA_VEHICLE_RAW2_DIST_SCALE,
                              &x0c, &y0c, &x1c, &y1c);
    CHECK(abs(x0c - x0b) < 35 && abs(y0c - y0b) < 35);
    CHECK(abs(x1c - x1b) < 35 && abs(y1c - y1b) < 35);
    iccoa_vehicle_reset_raw2_track();

    g_tests_passed++;
    printf("  [PASS] v1.3 AV regressions (audio M=1 guard, no-zero-pad pull, FAAD2 flush reconnect, RAW2 180-deg)!\n");
}

/* ============================================================================
 * Test 6: v1.5 Regressions (150ms idle_flush + BeginSequence Guard + Loss CB +
 *         Strict Paired {MPL8,167}->{MPL6,156}->{ANN8,112} + MUTE_USER + focus_want)
 * ============================================================================ */

typedef struct {
    int      vid_cbs;
    int      sleep_first_ms;
    int      aud_idle_flushes;
    int      loss_cbs;
    uint64_t last_rtp_gaps;
    uint64_t last_cc_gaps;
} v15_ts_sink_t;

static void on_v15_vid_bytes(void *u, const uint8_t *data, size_t len, int64_t pts) {
    (void)data; (void)len; (void)pts;
    v15_ts_sink_t *s = (v15_ts_sink_t *)u;
    s->vid_cbs++;
    if (s->vid_cbs == 1 && s->sleep_first_ms > 0) {
        iccoa_sleep_ms((uint32_t)s->sleep_first_ms);
    }
}

static void on_v15_vid_aud(void *u, int from_idle_timeout) {
    v15_ts_sink_t *s = (v15_ts_sink_t *)u;
    if (from_idle_timeout) {
        s->aud_idle_flushes++;
    }
}

static void on_v15_vid_loss(void *u, uint64_t rtp_gaps, uint64_t cc_gaps) {
    v15_ts_sink_t *s = (v15_ts_sink_t *)u;
    s->loss_cbs++;
    s->last_rtp_gaps = rtp_gaps;
    s->last_cc_gaps  = cc_gaps;
}

static void test_v15_mpegts_150ms_idle_loss_and_audio_pairing(void) {
    printf("[TEST 6] v1.5: 150ms idle_flush, BeginSequence post-cb timestamp, RTP/TS loss CB, paired MPL8/167 & focus_want...\n");

    /* 6a. Default idle_flush_ms == 150ms & multi-TS RTP with slow BeginSequence (200ms on TS#1)
     *     followed by fast 0ms TS#2..5 MUST keep vid_last_rx_ms monotonic (NEVER regress to now_ms
     *     and slice first IDR!) */
    CHECK(ICCOA_MPEGTS_DEFAULT_IDLE_MS == 150u);
    CHECK(ICCOA_MPEGTS_IDLE_FLUSH_MS == 150u);

    v15_ts_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    sink.sleep_first_ms = 200; /* Simulate 200ms BeginSequence stall on TS#1, then 0ms on TS#2..5 */

    iccoa_mpegts_t *ts = (iccoa_mpegts_t *)calloc(1, sizeof(*ts));
    CHECK(ts != NULL);
    iccoa_mpegts_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.on_video_bytes     = on_v15_vid_bytes;
    cfg.on_video_flush_aud = on_v15_vid_aud;
    cfg.on_video_loss      = on_v15_vid_loss;
    cfg.user               = &sink;
    cfg.idle_flush_ms      = 0u; /* Use v1.5 default 150ms */
    CHECK(iccoa_mpegts_init(ts, &cfg) == 0);

    uint8_t pes_idr[32];
    size_t pl = 0;
    pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x01; pes_idr[pl++] = 0xE0;
    pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x80; pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x00;
    pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x00; pes_idr[pl++] = 0x01;
    pes_idr[pl++] = 0x65; pes_idr[pl++] = 0x88; pes_idr[pl++] = 0x84; pes_idr[pl++] = 0x21;

    /* Pack 5 video TS packets into ONE single M==0 RTP packet (all sharing entry now_ms=1000) */
    uint8_t ts_batch[188 * 5], ts_pkt[188], rtp[1400];
    build_ts_pkt(ts_batch + 0 * 188, ICCOA_TS_FALLBACK_VIDEO_PID, 1, 0, pes_idr, pl);
    for (int k = 1; k < 5; k++) {
        uint8_t cont[8] = { 0x11, 0x22, 0x33, 0x44, (uint8_t)k, 0xAA, 0xBB, 0xCC };
        build_ts_pkt(ts_batch + (size_t)k * 188u, ICCOA_TS_FALLBACK_VIDEO_PID, 0, (uint8_t)k, cont, sizeof(cont));
    }
    size_t rlen = wrap_rtp_tcp(rtp, sizeof(rtp), 10, 90000, 0 /* M=0 */, 0, ts_batch, sizeof(ts_batch));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp, rlen, 1000ULL) == 0);
    CHECK(sink.vid_cbs == 5);

    iccoa_mpegts_stats_t mts;
    iccoa_mpegts_get_stats(ts, &mts);
    CHECK(mts.max_video_cb_ms >= 150u); /* TS#1 slow BeginSequence captured */

    /* CRITICAL REGRESSION (#113-2): Fast 0ms callbacks on TS#2..5 MUST NOT regress vid_last_rx_ms
     * back to 1000! At 1000 + max_video_cb_ms (immediately after feed returns, elapsed >= 200ms
     * from entry now_ms=1000!) AND up to +140ms afterwards, idle_flush MUST NOT chop the IDR! */
    uint64_t post_cb_ts = 1000ULL + mts.max_video_cb_ms;
    CHECK(iccoa_mpegts_check_idle_flush(ts, 1010ULL) == 0);
    CHECK(iccoa_mpegts_check_idle_flush(ts, 1200ULL) == 0);
    CHECK(iccoa_mpegts_check_idle_flush(ts, post_cb_ts) == 0);
    CHECK(iccoa_mpegts_check_idle_flush(ts, post_cb_ts + 140ULL) == 0);
    CHECK(sink.aud_idle_flushes == 0);

    /* At >= 150ms AFTER the monotonic post-callback timestamp, fallback idle AUD fires cleanly */
    CHECK(iccoa_mpegts_check_idle_flush(ts, post_cb_ts + 150ULL) == 1);
    CHECK(sink.aud_idle_flushes == 1);

    /* 6b. Video RTP seq gap & TS continuity_counter gap invoke on_video_loss */
    CHECK(sink.loss_cbs == 0);
    /* Jump RTP seq 10 -> 12 (skips seq 11) with contiguous CC=5 */
    build_ts_pkt(ts_pkt, ICCOA_TS_FALLBACK_VIDEO_PID, 0, 5, pes_idr + 9, 4);
    rlen = wrap_rtp_tcp(rtp, sizeof(rtp), 12, 90000, 0, 0, ts_pkt, sizeof(ts_pkt));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp, rlen, 2000ULL) == 0);
    CHECK(sink.loss_cbs == 1);
    CHECK(sink.last_rtp_gaps == 1u);

    /* Next contiguous RTP seq=13, but TS CC jumps 5 -> 9 (missing CC 6,7,8) */
    build_ts_pkt(ts_pkt, ICCOA_TS_FALLBACK_VIDEO_PID, 0, 9, pes_idr + 9, 4);
    rlen = wrap_rtp_tcp(rtp, sizeof(rtp), 13, 90000, 1, 0, ts_pkt, sizeof(ts_pkt));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp, rlen, 2010ULL) == 0);
    CHECK(sink.loss_cbs == 2);
    CHECK(sink.last_cc_gaps == 1u);

    /* Duplicate CC packet (CC=9 again) MUST NOT trigger spurious loss */
    build_ts_pkt(ts_pkt, ICCOA_TS_FALLBACK_VIDEO_PID, 0, 9, pes_idr + 9, 4);
    rlen = wrap_rtp_tcp(rtp, sizeof(rtp), 14, 90000, 1, 0, ts_pkt, sizeof(ts_pkt));
    CHECK(iccoa_mpegts_feed_rtp_tcp(ts, rtp, rlen, 2020ULL) == 0);
    CHECK(sink.loss_cbs == 2);

    iccoa_mpegts_get_stats(ts, &mts);
    CHECK(mts.rtp_seq_gaps == 1u && mts.ts_vid_cc_gaps == 1u && mts.video_loss_events == 2u);
    free(ts);

    /* 6c. v1.6 Strict paired stereo media routes {MPL8,167,9} -> {MPL6,156,3} (NO ANN8/112!),
     *     MUTE_USER active=8 detection, and focus_want input gating */
    CHECK(strcmp(ICCOA_AUDIO_DEFAULT_DEV, "/dev/snd/MPL8") == 0);
    CHECK(ICCOA_AUDIO_DEFAULT_CONN == 167);
    CHECK(strcmp(ICCOA_AUDIO_MIC_DEFAULT_DEV, "/dev/snd/MIC6") == 0);
    CHECK(strcmp(ICCOA_AUDIO_MIC_FALLBACK_DEV, "/dev/snd/MIC3") == 0);

    size_t rcnt = 0;
    const iccoa_audio_route_pair_t *routes = iccoa_audio_get_fallback_routes(&rcnt);
    CHECK(routes != NULL && rcnt == 2u);
    CHECK(strcmp(routes[0].dev, "/dev/snd/MPL8") == 0 && routes[0].conn == 167 && routes[0].expected_ms_ent_src == 9);
    CHECK(strcmp(routes[1].dev, "/dev/snd/MPL6") == 0 && routes[1].conn == 156 && routes[1].expected_ms_ent_src == 3);
    for (size_t i = 0; i < rcnt; i++) {
        /* Strictly forbidden mismatch: MPL6 + conn=167, and forbidden mono ANN8/112 auto fallback */
        CHECK(!(strcmp(routes[i].dev, "/dev/snd/MPL6") == 0 && routes[i].conn == 167));
        CHECK(strcmp(routes[i].dev, "/dev/snd/ANN8") != 0 && routes[i].conn != 112);
    }
    /* Manual CLI override helper still resolves conn=112 -> ANN8 if explicitly requested */
    CHECK(strcmp(iccoa_audio_dev_for_conn(112), "/dev/snd/ANN8") == 0);

    /* Auto-pairing when only dsi_conn_id is given */
    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.dsi_conn_id = 156;
    acfg.start_worker = 0;
    iccoa_audio_t *au156 = iccoa_audio_create(&acfg);
    CHECK(au156 != NULL);
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au156, &ast);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL6") == 0 && ast.active_conn == 156);
    iccoa_audio_destroy(au156);

    /* :6030/audio/focus response parser & active=8 (MUTE_USER) detection */
    bool muted = false;
    CHECK(iccoa_audio_check_focus_resp(200, "OK:err=0 active=8 confirmed=true", &muted) == 1 && muted == true);
    CHECK(iccoa_audio_check_focus_resp(200, "OK:err=0 active=80 confirmed=true", &muted) == 1 && muted == false);
    CHECK(iccoa_audio_check_focus_resp(200, "OK:err=0 active=167 confirmed=true", &muted) == 1 && muted == false);
    CHECK(iccoa_audio_check_focus_resp(200, "OK:err=0 confirmed=false active=8", &muted) == 0 && muted == true);

    /* focus_want gate: drops post-release audio so ALSA can never reopen 9~16ms after release */
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_get_stats(au, &ast);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL8") == 0 && ast.active_conn == 167 && ast.ms_ent_src == -1);

    int16_t tone[240 * 2];
    for (int i = 0; i < 240 * 2; i++) tone[i] = 12345;
    uint8_t adts_one[64];
    size_t adts_len = build_valid_adts_aac_48k_stereo(adts_one, sizeof(adts_one), 176, 0x10u, 0);

    iccoa_audio_focus_end(au);
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, tone, 240u) == 0);
    CHECK(iccoa_audio_feed_wfd_adts(au, adts_one, adts_len) == 0);
    CHECK(iccoa_audio_push_media_adts(au, ICCOA_AUDIO_STREAM_TTS, adts_one, adts_len) == 0);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_want == 0 && ast.music_buffered_frames == 0u && ast.gated_drops == 3u);

    iccoa_audio_focus_begin(au);
    CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, tone, 240u) == 240);
    int16_t mix_out[240 * 2];
    CHECK(iccoa_audio_mixer_pull(au, mix_out, 240u) == 240u);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_want == 1 && ast.last_peak_abs == 12345);
    iccoa_audio_destroy(au);

    g_tests_passed++;
    printf("  [PASS] v1.5/v1.6 MPEGTS 150ms idle/loss + paired MPL8/167->MPL6/156 + MUTE_USER + focus_want gate!\n");
}

/* ============================================================================
 * Test 7: v1.6 P0-1 Audio Focus Cooldown / In-Place Retry / Late-167 / Reset +
 *         P1-1 Vehicle /status Diff Detection (oem_override, active_ent_conn, active_conn)
 * ============================================================================ */

typedef struct {
    uint64_t now_ms;
    uint64_t sleep_total_ms;
    int      req_count;
    char     req_paths[32][96];
    uint64_t req_ts[32];
    int      resp_count;
    int      resp_idx;
    int      resp_codes[32];
    char     resp_bodies[32][192];
} mock_focus_env_t;

static void mock_focus_reset(mock_focus_env_t *e, uint64_t start_ms) {
    memset(e, 0, sizeof(*e));
    e->now_ms = start_ms;
}

static void mock_focus_push_resp(mock_focus_env_t *e, int http_code, const char *body) {
    CHECK(e->resp_count < 32);
    e->resp_codes[e->resp_count] = http_code;
    snprintf(e->resp_bodies[e->resp_count], sizeof(e->resp_bodies[0]), "%s", body ? body : "");
    e->resp_count++;
}

static uint64_t mock_focus_now_ms(void *user) {
    return ((mock_focus_env_t *)user)->now_ms;
}

static void mock_focus_sleep_ms(void *user, uint32_t ms) {
    mock_focus_env_t *e = (mock_focus_env_t *)user;
    e->now_ms += (uint64_t)ms;
    e->sleep_total_ms += (uint64_t)ms;
}

static int mock_focus_http_get(void *user, int port, const char *path,
                               char *out_body, size_t body_cap, int timeout_ms) {
    (void)port;
    (void)timeout_ms;
    mock_focus_env_t *e = (mock_focus_env_t *)user;
    if (e->req_count < 32) {
        snprintf(e->req_paths[e->req_count], sizeof(e->req_paths[0]), "%s", path ? path : "");
        e->req_ts[e->req_count] = e->now_ms;
    }
    e->req_count++;
    if (e->resp_idx < e->resp_count) {
        int code = e->resp_codes[e->resp_idx];
        snprintf(out_body, body_cap, "%s", e->resp_bodies[e->resp_idx]);
        e->resp_idx++;
        return code;
    }
    snprintf(out_body, body_cap, "OK: err=0 confirmed=true");
    return 200;
}

typedef struct {
    int                    cb_count;
    iccoa_vehicle_status_t last_st;
} mock_veh_diff_t;

static void on_mock_veh_status_diff(void *user, const iccoa_vehicle_status_t *st) {
    mock_veh_diff_t *d = (mock_veh_diff_t *)user;
    d->cb_count++;
    if (st) d->last_st = *st;
}

static void test_v16_audio_focus_state_machine_and_vehicle_status_diff(void) {
    printf("[TEST 7] v1.6 P0-1 Audio Focus State Machine + P1-1 Vehicle /status Diff...\n");

    /* 7a. 400ms post-release cooldown strictly enforced before next /audio/focus */
    mock_focus_env_t env;
    mock_focus_reset(&env, 10000ULL);
    iccoa_audio_focus_hooks_t hooks = {
        mock_focus_http_get, mock_focus_now_ms, mock_focus_sleep_ms, &env
    };

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);

    mock_focus_push_resp(&env, 200, "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");
    mock_focus_push_resp(&env, 200, "OK: released");
    mock_focus_push_resp(&env, 200, "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");

    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    CHECK(env.req_count == 1 && strcmp(env.req_paths[0], "/audio/focus?conn=167") == 0);

    env.now_ms = 10500ULL;
    iccoa_audio_focus_end(au);
    iccoa_audio_drive_focus_end_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && ast.last_focus_release_ms == 10500ULL);
    CHECK(env.req_count == 2 && strcmp(env.req_paths[1], "/audio/release") == 0);

    /* Immediately re-acquire at 0ms elapsed -> MUST enforce >=400ms cooldown before HTTP call! */
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167);
    CHECK(env.req_count == 3 && strcmp(env.req_paths[2], "/audio/focus?conn=167") == 0);
    CHECK(env.req_ts[2] >= 10500ULL + (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS);
    CHECK(env.sleep_total_ms >= (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS);
    iccoa_audio_destroy(au);

    /* 7b. err=0, confirmed=false (ev=fadedIn(21)) -> in-place retry 300ms up to 3x on MPL8/167 (NO fallback to 156!) */
    mock_focus_reset(&env, 20000ULL);
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    mock_focus_push_resp(&env, 200, "ERR: conn=167 ev=fadedIn(21) err=0 confirmed=false active=21 ent=21 amAvail=3");
    mock_focus_push_resp(&env, 200, "ERR: conn=167 ev=fadedIn(21) err=0 confirmed=false active=21 ent=21 amAvail=3");
    mock_focus_push_resp(&env, 200, "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");

    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    CHECK(env.req_count == 3);
    CHECK(strcmp(env.req_paths[0], "/audio/focus?conn=167") == 0);
    CHECK(strcmp(env.req_paths[1], "/audio/focus?conn=167") == 0);
    CHECK(strcmp(env.req_paths[2], "/audio/focus?conn=167") == 0);
    CHECK((env.req_ts[1] - env.req_ts[0]) >= (uint64_t)ICCOA_AUDIO_TRANSIT_RETRY_MS);
    CHECK((env.req_ts[2] - env.req_ts[1]) >= (uint64_t)ICCOA_AUDIO_TRANSIT_RETRY_MS);
    iccoa_audio_destroy(au);

    /* 7c. Late-arrival active=167 / ent=167 on fallback conn=156 response -> recognized as MPL8/167! */
    mock_focus_reset(&env, 30000ULL);
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    /* Initial 167 + 3 in-place transient retries all return confirmed=false */
    for (int i = 0; i < 4; i++) {
        mock_focus_push_resp(&env, 200, "ERR: conn=167 ev=fadedIn(21) err=0 confirmed=false active=21 ent=21 amAvail=3");
    }
    /* Next fallback call queries conn=156, but late-arriving active=167/ent=167 shows MPL8 actually won! */
    mock_focus_push_resp(&env, 200, "ERR: conn=156 ev=fadedIn(167) err=0 confirmed=false active=167 ent=167 amAvail=3");

    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    CHECK(env.req_count == 5);
    CHECK(strcmp(env.req_paths[4], "/audio/focus?conn=156") == 0);
    iccoa_audio_destroy(au);

    /* 7d. Hard fail on 167 -> fallback to MPL6/156 -> reset to MPL8/167 on end/reacquire/reset_primary (never cross-session locked!) */
    mock_focus_reset(&env, 40000ULL);
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    mock_focus_push_resp(&env, 200, "ERR: conn=167 err=5 confirmed=false active=21 ent=21");
    mock_focus_push_resp(&env, 200, "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
    mock_focus_push_resp(&env, 200, "OK: released");

    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 156);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);
    CHECK(env.req_count == 2);
    CHECK(strcmp(env.req_paths[0], "/audio/focus?conn=167") == 0);
    CHECK(strcmp(env.req_paths[1], "/audio/focus?conn=156") == 0);

    /* focus_end resets route back to MPL8/167 */
    iccoa_audio_focus_end(au);
    iccoa_audio_drive_focus_end_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);

    /* Downgrade again to MPL6/156, then verify focus_reacquire() resets back to MPL8/167 */
    mock_focus_push_resp(&env, 200, "ERR: conn=167 err=5 confirmed=false active=21 ent=21");
    mock_focus_push_resp(&env, 200, "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.active_conn == 156 && strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);

    iccoa_audio_focus_reacquire(au, 21);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    iccoa_audio_destroy(au);

    /* 7e. Both 167 and 156 hard fail -> ANN8/112 is NEVER attempted, retry backoff scheduled +3000ms */
    mock_focus_reset(&env, 50000ULL);
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    mock_focus_push_resp(&env, 200, "ERR: conn=167 err=5 confirmed=false");
    mock_focus_push_resp(&env, 200, "ERR: conn=156 err=5 confirmed=false");

    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0);
    CHECK(ast.next_focus_retry_ms >= 53000ULL);
    CHECK(env.req_count == 2);
    for (int i = 0; i < env.req_count; i++) {
        CHECK(strstr(env.req_paths[i], "112") == NULL);
        CHECK(strstr(env.req_paths[i], "ANN8") == NULL);
    }
    iccoa_audio_destroy(au);

    /* 7f. Optional runtime override file (/tmp/iccoa_force_audio_dev equivalent) */
    const char *force_path = "build/host/test_force_audio_dev.tmp";
    FILE *ff = fopen(force_path, "wb");
    CHECK(ff != NULL);
    fputs("/dev/snd/MPL6\n", ff);
    fclose(ff);

    mock_focus_reset(&env, 60000ULL);
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    acfg.force_dev_path = force_path;
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    mock_focus_push_resp(&env, 200, "OK: conn=156 err=0 confirmed=true active=156 ent=156");
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 156 && strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);
    CHECK(env.req_count == 1 && strcmp(env.req_paths[0], "/audio/focus?conn=156") == 0);

    /* While override file exists, reset_primary_route respects MPL6/156; once removed, restores MPL8/167 */
    iccoa_audio_reset_primary_route(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.active_conn == 156 && strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);
    (void)remove(force_path);
    iccoa_audio_reset_primary_route(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    iccoa_audio_destroy(au);

    /* 7g. P1-1 iccoa_vehicle_apply_status_json() diff detection for oem_override / active_ent_conn / active_conn */
    mock_veh_diff_t vd;
    memset(&vd, 0, sizeof(vd));
    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.on_status = on_mock_veh_status_diff;
    vcfg.user = &vd;
    iccoa_vehicle_t *veh = iccoa_vehicle_create(&vcfg);
    CHECK(veh != NULL);

    const char *j_base =
        "{\"nightMode\":{\"effectiveNight\":false},"
        "\"vehicle\":{\"speedKmh\":0.0,\"gearMode\":0,\"gear\":\"P\",\"reverseGear\":false,\"standstill\":true},"
        "\"oemOverride\":{\"active\":false},"
        "\"audioFocus\":{\"activeConn\":167,\"activeEntConn\":167},"
        "\"carplayActive\":false}";
    const char *j_oem =
        "{\"nightMode\":{\"effectiveNight\":false},"
        "\"vehicle\":{\"speedKmh\":0.0,\"gearMode\":0,\"gear\":\"P\",\"reverseGear\":false,\"standstill\":true},"
        "\"oemOverride\":{\"active\":true},"
        "\"audioFocus\":{\"activeConn\":167,\"activeEntConn\":167},"
        "\"carplayActive\":false}";
    const char *j_ent =
        "{\"nightMode\":{\"effectiveNight\":false},"
        "\"vehicle\":{\"speedKmh\":0.0,\"gearMode\":0,\"gear\":\"P\",\"reverseGear\":false,\"standstill\":true},"
        "\"oemOverride\":{\"active\":true},"
        "\"audioFocus\":{\"activeConn\":167,\"activeEntConn\":21},"
        "\"carplayActive\":false}";
    const char *j_conn =
        "{\"nightMode\":{\"effectiveNight\":false},"
        "\"vehicle\":{\"speedKmh\":0.0,\"gearMode\":0,\"gear\":\"P\",\"reverseGear\":false,\"standstill\":true},"
        "\"oemOverride\":{\"active\":true},"
        "\"audioFocus\":{\"activeConn\":156,\"activeEntConn\":21},"
        "\"carplayActive\":false}";

    CHECK(iccoa_vehicle_apply_status_json(veh, j_base, NULL) == 0 && vd.cb_count == 1);
    CHECK(vd.last_st.oem_override == 0 && vd.last_st.active_ent_conn == 167 && vd.last_st.active_conn == 167);
    /* Identical poll MUST NOT re-fire callback */
    CHECK(iccoa_vehicle_apply_status_json(veh, j_base, NULL) == 0 && vd.cb_count == 1);
    /* ONLY oemOverride.active flipped -> MUST fire! */
    CHECK(iccoa_vehicle_apply_status_json(veh, j_oem, NULL) == 0 && vd.cb_count == 2 && vd.last_st.oem_override == 1);
    /* ONLY activeEntConn flipped -> MUST fire! */
    CHECK(iccoa_vehicle_apply_status_json(veh, j_ent, NULL) == 0 && vd.cb_count == 3 && vd.last_st.active_ent_conn == 21);
    /* ONLY activeConn flipped -> MUST fire! */
    CHECK(iccoa_vehicle_apply_status_json(veh, j_conn, NULL) == 0 && vd.cb_count == 4 && vd.last_st.active_conn == 156);
    /* Identical again -> suppressed */
    CHECK(iccoa_vehicle_apply_status_json(veh, j_conn, NULL) == 0 && vd.cb_count == 4);
    iccoa_vehicle_destroy(veh);

    g_tests_passed++;
    printf("  [PASS] v1.6 P0-1 400ms cooldown + 300ms in-place retry + late-167 + no ANN8 + force override + P1-1 /status diff!\n");
}

/* ============================================================================
 * Test 8: v1.7.1 Built-in Audio Focus Port Fallback (:6030 -> :6035)
 * ============================================================================ */

typedef struct {
    uint64_t now_ms;
    int      fail_6030;
    int      custom_6030_code;
    char     custom_6030_body[160];
    int      fail_6035_167;
    int      calls_6030;
    int      calls_6035;
    int      req_count;
    int      req_ports[32];
    char     req_paths[32][96];
} mock_port_fb_env_t;

static uint64_t mock_pfb_now_ms(void *user) {
    return ((mock_port_fb_env_t *)user)->now_ms;
}

static void mock_pfb_sleep_ms(void *user, uint32_t ms) {
    ((mock_port_fb_env_t *)user)->now_ms += (uint64_t)ms;
}

static int mock_pfb_http_get(void *user, int port, const char *path,
                             char *out_body, size_t body_cap, int timeout_ms) {
    (void)timeout_ms;
    mock_port_fb_env_t *e = (mock_port_fb_env_t *)user;
    if (e->req_count < 32) {
        e->req_ports[e->req_count] = port;
        snprintf(e->req_paths[e->req_count], sizeof(e->req_paths[0]), "%s", path ? path : "");
    }
    e->req_count++;

    if (port == ICCOA_AUDIO_FOCUS_PORT_PRIMARY) {
        e->calls_6030++;
        if (e->fail_6030) {
            return -1; /* Simulate TCP ECONNREFUSED (VWTouaregPlus absent) */
        }
        if (e->custom_6030_code != 0) {
            snprintf(out_body, body_cap, "%s", e->custom_6030_body);
            return e->custom_6030_code;
        }
        if (strstr(path, "/audio/release") != NULL) {
            snprintf(out_body, body_cap, "OK: released=167");
            return 200;
        }
        snprintf(out_body, body_cap, "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");
        return 200;
    }

    if (port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK) {
        e->calls_6035++;
        if (strstr(path, "/audio/release") != NULL) {
            snprintf(out_body, body_cap, "OK: released=167 active=21 ent=21");
            return 200;
        }
        if (strstr(path, "conn=167") != NULL) {
            if (e->fail_6035_167) {
                snprintf(out_body, body_cap, "ERR: conn=167 ev=errConn(167,code=5) err=5 confirmed=false active=21 ent=21");
                return 200;
            }
            snprintf(out_body, body_cap, "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");
            return 200;
        }
        if (strstr(path, "conn=156") != NULL) {
            snprintf(out_body, body_cap, "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
            return 200;
        }
    }
    return -1;
}

static void test_v171_audio_focus_port_fallback_6030_to_6035(void) {
    printf("[TEST 8] v1.7.1 Audio Focus :6030 Primary vs :6035 Auto-Fallback...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;

    /* 8a. VWTouaregPlus (:6030) healthy -> :6035 MUST NEVER be touched for focus or release */
    mock_port_fb_env_t env;
    memset(&env, 0, sizeof(env));
    env.now_ms = 10000ULL;
    env.fail_6030 = 0;
    iccoa_audio_focus_hooks_t hooks = { mock_pfb_http_get, mock_pfb_now_ms, mock_pfb_sleep_ms, &env };

    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167 && ast.focus_port == 6030);
    CHECK(env.calls_6030 == 1 && env.calls_6035 == 0);

    iccoa_audio_focus_end(au);
    iccoa_audio_drive_focus_end_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && ast.focus_port == 6030);
    CHECK(env.calls_6030 == 2 && env.calls_6035 == 0);
    iccoa_audio_destroy(au);

    /* 8b. VWTouaregPlus (:6030) absent (code=-1) -> seamlessly switches to :6035 for focus & release */
    memset(&env, 0, sizeof(env));
    env.now_ms = 20000ULL;
    env.fail_6030 = 1;
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 167 && ast.focus_port == 6035);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
    CHECK(env.calls_6030 == 1 && env.calls_6035 == 1);
    CHECK(env.req_ports[0] == 6030 && env.req_ports[1] == 6035);
    CHECK(strcmp(env.req_paths[1], "/audio/focus?conn=167") == 0);

    iccoa_audio_focus_end(au);
    iccoa_audio_drive_focus_end_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && ast.focus_port == 6035);
    CHECK(env.calls_6030 == 2 && env.calls_6035 == 2);
    CHECK(env.req_ports[2] == 6030 && env.req_ports[3] == 6035);
    CHECK(strcmp(env.req_paths[3], "/audio/release") == 0);
    iccoa_audio_destroy(au);

    /* 8c. :6030 absent + :6035 returns err=5 on 167 -> paired fallback MPL6/156 succeeds via :6035 */
    memset(&env, 0, sizeof(env));
    env.now_ms = 30000ULL;
    env.fail_6030 = 1;
    env.fail_6035_167 = 1;
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 1 && ast.active_conn == 156 && ast.focus_port == 6035);
    CHECK(strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);
    CHECK(env.calls_6030 == 2 && env.calls_6035 == 2);
    CHECK(strcmp(env.req_paths[3], "/audio/focus?conn=156") == 0);
    iccoa_audio_destroy(au);

    /* 8d. :6030 reachable (HTTP 200 ERR: not bound) -> MUST NOT fall back to :6035 */
    memset(&env, 0, sizeof(env));
    env.now_ms = 40000ULL;
    env.fail_6030 = 0;
    env.custom_6030_code = 200;
    snprintf(env.custom_6030_body, sizeof(env.custom_6030_body), "ERR: DSIAudioManagement not bound yet");
    au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    iccoa_audio_set_focus_hooks(au, &hooks);
    iccoa_audio_focus_begin(au);
    iccoa_audio_drive_focus_begin_sync(au);
    iccoa_audio_get_stats(au, &ast);
    CHECK(ast.focus_held == 0 && env.calls_6030 == 1 && env.calls_6035 == 0);
    iccoa_audio_destroy(au);

    g_tests_passed++;
    printf("  [PASS] v1.7.1 :6030 primary untouched when healthy + :6035 seamless fallback for focus/156/release!\n");
}

/* ============================================================================
 * Test 9: v1.8.0 Full-Duplex Call Audio (Mode A/B/C), TEL6/168 Probe,
 *         MIC6 Idempotent Reuse, MS_ENT Strict Gate & Live MUTE_USER Sync
 * ============================================================================ */

typedef struct {
    uint64_t now_ms;
    uint32_t sleep_total_ms;
    int      fail_6030;
    int      fail_6035;
    int      calls_6030;
    int      calls_6035;
    int      tel_probe_calls;
    int      tel_probe_6030_calls;
    int      tel_rel_calls;
    int      tel_rel_6030_calls;
    int      ent156_calls;
    int      ent_rel_calls;
    int      pause_167;
    int      mute_167;
    int      pause_168;
    int      ok_wrong_active_168;
    int      ms_ent_src_val;
    int      ms_ent_reads;
} v18_mock_env_t;

static uint64_t v18_mock_now_ms(void *user) {
    return ((v18_mock_env_t *)user)->now_ms;
}

static void v18_mock_sleep_ms(void *user, uint32_t ms) {
    v18_mock_env_t *e = (v18_mock_env_t *)user;
    e->sleep_total_ms += ms;
    e->now_ms += (uint64_t)ms;
}

static int v18_mock_read_ms_ent(void *user, int *out_src, int *out_dst) {
    v18_mock_env_t *e = (v18_mock_env_t *)user;
    e->ms_ent_reads++;
    if (out_src) *out_src = e->ms_ent_src_val;
    if (out_dst) *out_dst = (e->ms_ent_src_val > 0) ? 1 : 0;
    return 0;
}

static int v18_mock_http_get(void *user, int port, const char *path,
                             char *out_body, size_t body_cap, int timeout_ms) {
    (void)timeout_ms;
    v18_mock_env_t *e = (v18_mock_env_t *)user;
    if (port == ICCOA_AUDIO_FOCUS_PORT_PRIMARY) {
        e->calls_6030++;
        if (strstr(path, "/audio/focus?conn=168") != NULL) e->tel_probe_6030_calls++;
        if (strstr(path, "/audio/release?conn=168") != NULL) e->tel_rel_6030_calls++;
        if (e->fail_6030) return -1;
    } else if (port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK) {
        e->calls_6035++;
        if (e->fail_6035) return -1;
    } else {
        return -1;
    }

    if (strstr(path, "/audio/focus?conn=168") != NULL) {
        e->tel_probe_calls++;
        if (e->pause_168) {
            snprintf(out_body, body_cap,
                     "ERR: conn=168 ev=pauseConn(168) err=0 confirmed=false active=104 ent=167");
        } else if (e->ok_wrong_active_168) {
            snprintf(out_body, body_cap,
                     "OK: conn=168 ev=fadedIn(168) err=0 confirmed=true active=104 ent=167");
        } else {
            snprintf(out_body, body_cap,
                     "OK: conn=168 ev=fadedIn(168) err=0 confirmed=true active=168 ent=167");
        }
        return 200;
    }
    if (strstr(path, "/audio/release?conn=168") != NULL) {
        e->tel_rel_calls++;
        snprintf(out_body, body_cap, "OK: released=168 active=167 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/release") != NULL) {
        e->ent_rel_calls++;
        snprintf(out_body, body_cap, "OK: released=167 active=21 ent=21");
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=167") != NULL) {
        if (e->pause_167) {
            snprintf(out_body, body_cap,
                     "OK: conn=167 ev=pauseConn(167) err=0 confirmed=true active=104 ent=167");
        } else if (e->mute_167) {
            snprintf(out_body, body_cap,
                     "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=8 ent=167");
        } else {
            snprintf(out_body, body_cap,
                     "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");
        }
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=156") != NULL) {
        e->ent156_calls++;
        snprintf(out_body, body_cap,
                 "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
        return 200;
    }
    return -1;
}

static void test_v18_call_duplex_tel6_ms_ent_and_mic_reuse(void) {
    printf("[TEST 9] v1.8.0 Full-Duplex Call (Mode A/B/C), TEL6/168, MIC6 Reuse, MS_ENT Gate & MUTE Sync...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;

    /* 9a. Mode A: Pure USB full-duplex call (MODEM_CALL 16kHz 2ch + MIC active -> voice @ -2dB, music=0!) */
    {
        v18_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 10000ULL;
        iccoa_audio_focus_hooks_t hooks = { v18_mock_http_get, v18_mock_now_ms, v18_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        iccoa_audio_on_vehicle_active_conn(au, 167);

        /* Start MIC6 (16kHz 1ch) and verify 3x idempotent reuse + param-change restart */
        CHECK(iccoa_audio_mic_start(au, 16000, 1, NULL, NULL) == 0);
        CHECK(iccoa_audio_mic_start(au, 16000, 1, NULL, NULL) == 0);
        CHECK(iccoa_audio_mic_start(au, 16000, 1, NULL, NULL) == 0);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.mic_active == 1 && ast.mic_starts == 1u && ast.mic_reuses == 2u);

        /* Push simultaneous Music (10000) + MODEM_CALL (type=2, 16kHz 2ch, 8000) while MIC is active! */
        int16_t music48[480 * 2];
        for (int i = 0; i < 480 * 2; i++) music48[i] = 10000;
        int16_t call16[160 * 2];
        for (int i = 0; i < 160 * 2; i++) call16[i] = 8000;

        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, music48, 480u) == 480);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_MODEM_CALL, true);
        int pushed = iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call16, 160u);
        CHECK(pushed >= 478 && pushed <= 482);

        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.call_route_mode == ICCOA_CALL_ROUTE_USB_DUPLEX);
        CHECK(ast.phone_call_active == 0);

        int16_t out[480 * 2];
        CHECK(iccoa_audio_mixer_pull(au, out, 480u) == 480u);
        /* Expected: music * 0 + call * 204 / 256 = 8000 * 204 >> 8 = 6375 (NEVER muted by mic_active!) */
        int expected_call = (8000 * ICCOA_AUDIO_GAIN_CALL_OV_Q8) >> 8;
        CHECK(out[100] >= expected_call - 4 && out[100] <= expected_call + 4);
        CHECK(out[101] >= expected_call - 4 && out[101] <= expected_call + 4);

        /* Verify MODEM_CALL ADTS AAC is ALSO accepted & decoded (no hard drop!) */
        uint8_t adts_call[512];
        size_t adts_len = build_valid_adts_aac_48k_stereo(adts_call, sizeof(adts_call), 180, 0x10u, 0);
        CHECK(adts_len > 7u);
        int aac_fr0 = iccoa_audio_push_media_adts(au, ICCOA_AUDIO_STREAM_MODEM_CALL, adts_call, adts_len);
        int aac_fr1 = iccoa_audio_push_media_adts(au, ICCOA_AUDIO_STREAM_MODEM_CALL, adts_call, adts_len);
        CHECK(aac_fr0 >= 0 && aac_fr1 == 1024);

        /* Stop call stream & advance past 500ms duplex hold -> half-duplex VR MIC MUST still mute music & TTS! */
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_MODEM_CALL, false);
        env.now_ms += 600ULL;
        iccoa_audio_flush(au);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, music48, 480u) == 480);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_TTS, 16000, 1, call16, 160u) > 0);
        CHECK(iccoa_audio_mixer_pull(au, out, 480u) == 480u);
        for (int i = 0; i < 480 * 2; i++) CHECK(out[i] == 0);

        /* MIC restart on changed sample rate */
        CHECK(iccoa_audio_mic_start(au, 48000, 1, NULL, NULL) == 0);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.mic_starts == 2u && ast.mic_reuses == 2u);
        iccoa_audio_mic_stop(au);
        iccoa_audio_destroy(au);
    }

    /* 9b. Mode B: Pure BT HFP yield (activeConn=104, no type=1/2 PCM) -> pauses ALSA, KEEPS ent=167, counts cdrop! */
    {
        v18_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 20000ULL;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v18_mock_http_get, v18_mock_now_ms, v18_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && ast.ms_ent_src == 9);

        iccoa_audio_on_vehicle_active_conn(au, 104);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.phone_call_active == 1);
        CHECK(ast.call_route_mode == ICCOA_CALL_ROUTE_HFP_YIELD);
        CHECK(ast.focus_held == 1 && env.ent_rel_calls == 0); /* NEVER released ent=167! */

        int16_t mus[160 * 2];
        for (int i = 0; i < 160 * 2; i++) mus[i] = 4000;
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, mus, 160u) == 0);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_TTS, 16000, 1, mus, 160u) == 0);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.call_yield_drops == 2u && ast.gated_drops == 0u);

        /* HFP ends (activeConn -> 167): immediately unpauses without any HTTP release/reacquire! */
        iccoa_audio_on_vehicle_active_conn(au, 167);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.phone_call_active == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_NONE && ast.focus_held == 1);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, mus, 160u) == 160);
        iccoa_audio_destroy(au);
    }

    /* 9c. Mode C: HFP(104) + S26U type=2 conflict -> TEL6/168 STRICTLY via built-in :6035 (NEVER :6030!),
     *     (L+R)>>1 downmix, anti-ping-pong on activeConn=168, explicit stop, hangup edge & 600ms timeout release */
    {
        v18_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 30000ULL;
        env.fail_6030 = 0; /* :6030 is ONLINE for ent=167 -> proves conn=168 NEVER touches :6030! */
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v18_mock_http_get, v18_mock_now_ms, v18_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        CHECK(env.calls_6030 == 1 && env.calls_6035 == 0); /* ent=167 still uses primary :6030 */
        iccoa_audio_on_vehicle_active_conn(au, 104);

        int16_t call_st[160 * 2];
        for (int i = 0; i < 160; i++) {
            call_st[i * 2]     = 10000;
            call_st[i * 2 + 1] = 2000;
        }
        /* Frames 1 & 2 (< 3 threshold): MUST NOT probe 168 yet */
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u) == 0);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u) == 0);
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 0);

        /* Frame 3 (>= 3 threshold): probes /audio/focus?conn=168 STRICTLY via :6035 (0 hits on :6030!) */
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u) == 0);
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 1 && env.tel_probe_6030_calls == 0 && env.calls_6030 == 1 && env.calls_6035 == 1);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 1 && ast.call_route_mode == ICCOA_CALL_ROUTE_TEL6_168);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && ast.focus_port == 6030);

        /* Frame 4 routes directly into TEL6 with exact (L+R)>>1 = 6000 downmix */
        int tpush = iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        CHECK(tpush == 160);
        int16_t tel_out[640];
        size_t tgot = iccoa_audio_tel_pull(au, tel_out, 640u);
        CHECK(tgot >= 160u);
        CHECK(tel_out[tgot - 1u] == 6000);

        /* Anti-ping-pong: vehicle :6030/status now reports activeConn=168 -> MUST stay held! */
        iccoa_audio_on_vehicle_active_conn(au, 168);
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 1 && env.tel_rel_calls == 0);

        /* Explicit stream stop (type=2 playing=false) -> releases ONLY conn=168 via :6035, keeps ent=167! */
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_MODEM_CALL, true);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_MODEM_CALL, false);
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && env.tel_rel_calls == 1 && env.tel_rel_6030_calls == 0 && env.ent_rel_calls == 0);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && env.calls_6030 == 1);

        /* P2-a: Hangup edge iccoa_audio_on_call_ended() immediately releases TEL6/168 (no 600ms wait!) */
        iccoa_audio_on_vehicle_active_conn(au, 104);
        env.now_ms = 32000ULL;
        for (int k = 0; k < 3; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 1);
        iccoa_audio_on_call_ended(au);
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && env.tel_rel_calls == 2 && env.tel_rel_6030_calls == 0);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167);

        /* 600ms idle timeout release test */
        iccoa_audio_on_vehicle_active_conn(au, 104);
        env.now_ms = 35000ULL;
        for (int k = 0; k < 3; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 1);
        iccoa_audio_tick(au, 35599ULL); /* < 600ms -> stays held */
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 1 && env.tel_rel_calls == 2);
        iccoa_audio_tick(au, 35600ULL); /* >= 600ms -> releases 168 via :6035 */
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && env.tel_rel_calls == 3 && env.tel_rel_6030_calls == 0
              && ast.focus_held == 1 && ast.active_conn == 167);
        iccoa_audio_destroy(au);
    }

    /* 9d. Mode C blocked: (1) pauseConn(168) from :6035, (2) :6035 unreachable while :6030 online,
     *     (3) client-side reject cleanup on OK with active=104 -> NEVER touches :6030, MPL8/167 intact! */
    {
        /* 9d-1: :6035 reports ERR ev=pauseConn(168) active=104 */
        v18_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 40000ULL;
        env.pause_168 = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v18_mock_http_get, v18_mock_now_ms, v18_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);

        int16_t call_st[160 * 2];
        memset(call_st, 0x10, sizeof(call_st));
        for (int k = 0; k < 3; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_HFP_CONFLICT);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
        CHECK(env.tel_probe_calls == 1 && env.tel_probe_6030_calls == 0
              && env.tel_rel_calls == 0 && env.ent_rel_calls == 0);

        /* Subsequent 10 frames MUST NOT re-probe or spam */
        for (int k = 0; k < 10; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
            iccoa_audio_drive_tel_probe_sync(au);
        }
        CHECK(env.tel_probe_calls == 1 && env.tel_probe_6030_calls == 0);
        iccoa_audio_destroy(au);

        /* 9d-2: :6035 unreachable while :6030 is ONLINE -> safe HFP_CONFLICT, 0 hits on :6030 for 168! */
        memset(&env, 0, sizeof(env));
        env.now_ms = 42000ULL;
        env.fail_6035 = 1;
        env.ms_ent_src_val = 9;
        au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);
        for (int k = 0; k < 3; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_HFP_CONFLICT);
        CHECK(env.tel_probe_6030_calls == 0 && env.calls_6030 == 1 && env.calls_6035 == 1);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167);
        iccoa_audio_destroy(au);

        /* 9d-3: :6035 returns OK confirmed=true with active=104 (client-side reject) -> sends cleanup
         *       /audio/release?conn=168 ONLY to :6035 so :6035 never leaks heldSpeechConn=168! */
        memset(&env, 0, sizeof(env));
        env.now_ms = 44000ULL;
        env.ok_wrong_active_168 = 1;
        env.ms_ent_src_val = 9;
        au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);
        for (int k = 0; k < 3; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_HFP_CONFLICT);
        CHECK(env.tel_probe_calls == 1 && env.tel_rel_calls == 1
              && env.tel_probe_6030_calls == 0 && env.tel_rel_6030_calls == 0);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167);
        iccoa_audio_destroy(au);
    }

    /* 9e. P1-1: is_paused / active=104 / active=8 / MS_ENT==0 NEVER degrades MPL8/167 -> MPL6/156;
     *           persistent non-zero wrong MS_ENT==3 DOES degrade after 3x50ms; unpause refreshes MS_ENT! */
    {
        iccoa_audio_focus_resp_info_t pi;
        iccoa_audio_parse_focus_resp(200,
            "OK: conn=167 ev=pauseConn(167) err=0 confirmed=true active=104 ent=167", 167, &pi);
        CHECK(pi.ok_confirmed && pi.is_paused && pi.active_conn == 104 && pi.ent_conn == 167);

        /* Case 1: pauseConn(167) active=104 + MS_ENT=0 -> MUST NOT degrade to MPL6/156; unpause refreshes to 9 */
        v18_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 50000ULL;
        env.pause_167 = 1;
        env.ms_ent_src_val = 0;
        iccoa_audio_focus_hooks_t hooks = { v18_mock_http_get, v18_mock_now_ms, v18_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
        CHECK(ast.ms_ent_verify_pending == 1 && env.ent156_calls == 0);

        /* Unpause: activeConn becomes 167 and AHUB switches to src=9 -> refreshes ms_ent_src! */
        env.ms_ent_src_val = 9;
        iccoa_audio_on_vehicle_active_conn(au, 167);
        iccoa_audio_drive_ms_ent_refresh_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ms_ent_src == 9 && ast.ms_ent_verify_pending == 0 && ast.active_conn == 167);
        iccoa_audio_destroy(au);

        /* Case 2: active=167 (!is_paused, !muted) + MS_ENT==0 across 3x50ms retries -> MUST NOT degrade! */
        memset(&env, 0, sizeof(env));
        env.now_ms = 60000ULL;
        env.ms_ent_src_val = 0;
        au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
        CHECK(env.ent156_calls == 0 && env.ms_ent_reads == 4 && env.sleep_total_ms == 150u);
        iccoa_audio_destroy(au);

        /* Case 3: active=167 (!is_paused, !muted) + definite wrong non-zero MS_ENT==3 -> degrades to MPL6/156! */
        memset(&env, 0, sizeof(env));
        env.now_ms = 70000ULL;
        env.ms_ent_src_val = 3;
        au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v18_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.active_conn == 156 && strcmp(ast.dev_name, "/dev/snd/MPL6") == 0);
        CHECK(env.ent156_calls == 1 && ast.ms_ent_src == 3);
        iccoa_audio_destroy(au);

        /* Case 4: P1-2 live user_muted sync + P2 prebuffer targets */
        au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_user_muted(au, true);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.user_muted == 1);
        iccoa_audio_on_vehicle_active_conn(au, 167);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.user_muted == 0);
        iccoa_audio_on_vehicle_active_conn(au, 8);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.user_muted == 1);
        iccoa_audio_set_user_muted(au, false);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.user_muted == 0);
        CHECK(iccoa_audio_calc_prebuf_frames(false) == ICCOA_AUDIO_PREBUF_MUSIC_FRAMES);
        CHECK(iccoa_audio_calc_prebuf_frames(true) == ICCOA_AUDIO_PREBUF_CALL_FRAMES);
        iccoa_audio_destroy(au);
    }

    g_tests_passed++;
    printf("  [PASS] v1.8.0 Mode A/B/C call routing, TEL6/168, MIC6 reuse, MS_ENT gate & live MUTE sync!\n");
}

typedef struct {
    uint64_t now_ms;
    uint32_t sleep_total_ms;
    int      not_bound_6030;
    int      calls_6030;
    int      calls_6035;
    int      hfp_active;
    int      yield_clears_hfp;
    int      yield_fail;
    int      reject_168_always;
    int      pause_167_active_conn;
    int      tel_probe_calls;
    int      tel_rel_calls;
    int      hfp_yield_calls;
    int      hfp_restore_calls;
    int      ent156_calls;
    int      ms_ent_src_val;
} v19_mock_env_t;

static uint64_t v19_mock_now_ms(void *user) {
    return ((v19_mock_env_t *)user)->now_ms;
}

static void v19_mock_sleep_ms(void *user, uint32_t ms) {
    v19_mock_env_t *e = (v19_mock_env_t *)user;
    e->sleep_total_ms += ms;
    e->now_ms += (uint64_t)ms;
}

static int v19_mock_read_ms_ent(void *user, int *out_src, int *out_dst) {
    v19_mock_env_t *e = (v19_mock_env_t *)user;
    if (out_src) *out_src = e->ms_ent_src_val;
    if (out_dst) *out_dst = (e->ms_ent_src_val > 0) ? 1 : 0;
    return 0;
}

static int v19_mock_http_get(void *user, int port, const char *path,
                             char *out_body, size_t body_cap, int timeout_ms) {
    (void)timeout_ms;
    v19_mock_env_t *e = (v19_mock_env_t *)user;
    if (port == ICCOA_AUDIO_FOCUS_PORT_PRIMARY) {
        e->calls_6030++;
        if (e->not_bound_6030) {
            snprintf(out_body, body_cap, "ERR: DSIAudioManagement not bound yet");
            return 200;
        }
    } else if (port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK) {
        e->calls_6035++;
    } else {
        return -1;
    }

    if (strstr(path, "/audio/hfp_yield") != NULL) {
        e->hfp_yield_calls++;
        if (e->yield_fail) {
            snprintf(out_body, body_cap, "ERR: hfp_yield no_action active=104 ent=167");
            return 200;
        }
        if (e->yield_clears_hfp) {
            e->hfp_active = 0;
            snprintf(out_body, body_cap,
                     "OK: yielded=true cleared=true method=bt active=167 ent=167");
            return 200;
        }
        snprintf(out_body, body_cap,
                 "OK: yielded=partial cleared=false method=dsi active=104 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/hfp_restore") != NULL) {
        e->hfp_restore_calls++;
        snprintf(out_body, body_cap, "OK: restored=true active=167 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=168") != NULL) {
        e->tel_probe_calls++;
        if (e->reject_168_always) {
            snprintf(out_body, body_cap,
                     "ERR: conn=168 ev=errorConn(168) err=5 confirmed=false active=%d ent=167",
                     e->hfp_active ? 104 : 167);
            return 200;
        }
        if (e->hfp_active) {
            snprintf(out_body, body_cap,
                     "ERR: conn=168 ev=pauseConn(168) err=0 confirmed=false active=104 ent=167");
            return 200;
        }
        snprintf(out_body, body_cap,
                 "OK: conn=168 ev=fadedIn(168) err=0 confirmed=true active=168 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/release?conn=168") != NULL) {
        e->tel_rel_calls++;
        snprintf(out_body, body_cap, "OK: released=168 active=167 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=167") != NULL) {
        if (e->pause_167_active_conn > 0) {
            snprintf(out_body, body_cap,
                     "OK: conn=167 ev=pauseConn(167) err=0 confirmed=true active=%d ent=167",
                     e->pause_167_active_conn);
            return 200;
        }
        snprintf(out_body, body_cap,
                 "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true active=167 ent=167");
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=156") != NULL) {
        e->ent156_calls++;
        snprintf(out_body, body_cap,
                 "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
        return 200;
    }
    return -1;
}

static void test_v19_call_hfp_yield_and_boot_retry(void) {
    printf("[TEST 10] v1.9.0 Call#1 Focus-Bypass, Auto HFP-Yield/Restore, Boot 400ms Retry & Anti-Degrade...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;

    /* 10a. A1 Call #1 bug fix: focus_want==0 + call_session_active==1 + HFP 104
     *      MUST NOT drop type=2 PCM into gdrop; MUST auto-yield HFP via :6035, acquire TEL6/168,
     *      deliver audio, and release 168 + restore HFP on hangup! */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 10000ULL;
        env.hfp_active = 1;
        env.yield_clears_hfp = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);

        /* Focus NOT acquired yet (focus_want==0, e.g. released in background or deferred on entry),
         * CallInfo sets call_session_active=1 and vehicle reports activeConn=104 */
        iccoa_audio_focus_end(au);
        iccoa_audio_drive_focus_end_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);
        iccoa_audio_set_call_session_active(au, true);

        int16_t call_st[160 * 2];
        for (int i = 0; i < 160; i++) {
            call_st[i * 2]     = 12000;
            call_st[i * 2 + 1] = 4000;
        }
        for (int k = 0; k < 4; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_want == 0 && ast.call_session_active == 1);
        CHECK(ast.gated_drops == 0u);
        CHECK(ast.call_voice_rx_pkts == 4u && ast.call_first_rx_ms == 10000ULL);

        /* Single probe call: tries 168 -> blocked by 104 -> calls /audio/hfp_yield -> retries 168 -> OK! */
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(env.tel_probe_calls == 2 && env.hfp_yield_calls == 1 && env.calls_6030 == 0);
        CHECK(ast.tel_focus_held == 1 && ast.tel_probe_ok == 1u && ast.tel_probe_reqs == 2u);
        CHECK(ast.tel_hfp_yielded == 1 && ast.tel_hfp_yield_reqs == 1u && ast.tel_hfp_yield_ok == 1u);
        CHECK(ast.call_route_mode == ICCOA_CALL_ROUTE_TEL6_168);

        /* Push & pull TEL6 mono audio: (12000+4000)/2 = 8000 */
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u) == 160);
        int16_t tel_out[640];
        size_t tgot = iccoa_audio_tel_pull(au, tel_out, 640u);
        CHECK(tgot >= 160u && tel_out[tgot - 1u] == 8000);

        /* Hangup: releases 168 and automatically calls /audio/hfp_restore! */
        iccoa_audio_on_call_ended(au);
        iccoa_audio_drive_tel_release_sync(au);
        iccoa_audio_drive_hfp_restore_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.tel_focus_held == 0 && ast.tel_hfp_yielded == 0 && ast.call_session_active == 0);
        CHECK(env.tel_rel_calls == 1 && env.hfp_restore_calls == 1 && ast.tel_hfp_restores == 1u);
        iccoa_audio_destroy(au);
    }

    /* 10b. A1 Mode A emergency rescue: hfp_yield clears 104 cleanly yet 168 is declined ->
     *      automatically switches to Mode A USB full-duplex on MPL8/167, restores HFP on hangup! */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 20000ULL;
        env.hfp_active = 1;
        env.yield_clears_hfp = 1;
        env.reject_168_always = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);
        iccoa_audio_set_call_session_active(au, true);

        int16_t call_st[160 * 2];
        for (int i = 0; i < 160 * 2; i++) call_st[i] = 7000;
        for (int k = 0; k < 4; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(env.hfp_yield_calls == 1 && ast.tel_hfp_yielded == 1 && ast.tel_focus_held == 0);
        CHECK(ast.phone_call_active == 0 && ast.call_route_mode == ICCOA_CALL_ROUTE_USB_DUPLEX);

        /* Next voice PCM frame flows straight into MPL8/167 full-duplex mixer! */
        int pushed = iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        CHECK(pushed >= 478 && pushed <= 482);
        int16_t out[480 * 2];
        CHECK(iccoa_audio_mixer_pull(au, out, 480u) == 480u);
        int exp_v = (7000 * ICCOA_AUDIO_GAIN_CALL_OV_Q8) >> 8;
        CHECK(out[100] >= exp_v - 4 && out[100] <= exp_v + 4);

        /* Hangup still restores BT HFP cleanly! */
        iccoa_audio_on_call_ended(au);
        iccoa_audio_drive_hfp_restore_sync(au);
        CHECK(env.hfp_restore_calls == 1);
        iccoa_audio_destroy(au);
    }

    /* 10c. A1 Anti-latch retry: route flip (104 -> 106) and 3000ms cooldown allow up to 3 probes, then stop */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 30000ULL;
        env.hfp_active = 1;
        env.yield_fail = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_use_tel6(au, true);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);

        int16_t call_st[160 * 2];
        memset(call_st, 0x10, sizeof(call_st));
        for (int k = 0; k < 4; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        }
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 1 && env.hfp_yield_calls == 1);

        /* Same timestamp, same conn=104 -> throttled (no spam) */
        for (int k = 0; k < 5; k++) {
            (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
            iccoa_audio_drive_tel_probe_sync(au);
        }
        CHECK(env.tel_probe_calls == 1);

        /* HFP conn changes 104 -> 106 -> triggers probe #2 immediately! */
        env.now_ms += 200ULL;
        iccoa_audio_on_vehicle_active_conn(au, 106);
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 2);

        /* After 3000ms cooldown with active voice -> triggers probe #3! */
        env.now_ms += ICCOA_AUDIO_TEL_PROBE_RETRY_MS;
        (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 3);

        /* Reached ICCOA_AUDIO_TEL_PROBE_MAX_TRIES (3) -> stays capped even after +5000ms */
        env.now_ms += 5000ULL;
        (void)iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u);
        iccoa_audio_drive_tel_probe_sync(au);
        CHECK(env.tel_probe_calls == 3);
        iccoa_audio_destroy(au);
    }

    /* 10d. A3 Cold-boot "not bound yet": 400ms fast retry, keeps :6030 ownership <12s, falls back :6035 at >=12s */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 50000ULL;
        env.not_bound_6030 = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);

        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 0 && env.calls_6030 == 1 && env.calls_6035 == 0);
        CHECK(ast.next_focus_retry_ms == 50000ULL + ICCOA_AUDIO_NOT_BOUND_RETRY_MS);

        /* At +11.9s: STILL preserves :6030 ownership (0 calls to :6035!) */
        env.now_ms = 50000ULL + ICCOA_AUDIO_NOT_BOUND_FB_MS - 100ULL;
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 0 && env.calls_6035 == 0);

        /* At +12.0s: persistent stall triggers emergency :6035 fallback -> focus acquired! */
        env.now_ms = 50000ULL + ICCOA_AUDIO_NOT_BOUND_FB_MS;
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.focus_port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK && env.calls_6035 == 1);
        iccoa_audio_destroy(au);
    }

    /* 10e. A5 Anti-regression lock: ev=pauseConn with active in {8,104,106,112} + MS_ENT==0 -> 0 degrade to 156! */
    {
        const int test_conns[4] = { 8, 104, 106, 112 };
        for (int idx = 0; idx < 4; idx++) {
            v19_mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.now_ms = 80000ULL + (uint64_t)idx * 1000ULL;
            env.pause_167_active_conn = test_conns[idx];
            env.ms_ent_src_val = 0;
            iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

            iccoa_audio_t *au = iccoa_audio_create(&acfg);
            CHECK(au != NULL);
            iccoa_audio_set_focus_hooks(au, &hooks);
            iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);
            iccoa_audio_focus_begin(au);
            iccoa_audio_drive_focus_begin_sync(au);

            iccoa_audio_stats_t ast;
            iccoa_audio_get_stats(au, &ast);
            CHECK(ast.focus_held == 1 && ast.active_conn == 167);
            CHECK(strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
            CHECK(env.ent156_calls == 0);
            iccoa_audio_destroy(au);
        }
    }

    /* 10f. A2/A3 constant sanity checks */
    CHECK(ICCOA_AUDIO_ALSA_FRAGS_MAX == 12);
    CHECK(ICCOA_AUDIO_IDLE_PREPARE_MS == 60u);
    CHECK(ICCOA_AUDIO_NOT_BOUND_RETRY_MS == 400u);
    CHECK(ICCOA_AUDIO_NOT_BOUND_FB_MS == 12000u);

    g_tests_passed++;
    printf("  [PASS] v1.9.0 Call#1 bypass, auto HFP-yield/restore, Mode A rescue, 400ms boot retry & anti-degrade!\n");
}

static void test_v191_three_bus_mix_mode_a_default_and_session_hfp(void) {
    printf("[TEST 11] v1.9.1 3-Sub-Bus Parallel Mix, 60ms Call Prebuf/Burst Cushion & Default Mode A + Session HFP...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;

    /* 11a. P0 Phenomenon C1: Simultaneous RING (type=4) + NOTIF (type=5) + silent MODEM_CALL (type=2)
     *      for 20x 40ms packets (800ms) -> 0 ring_drops, parallel 1.00x timeline mix (NO 3x FIFO splice!),
     *      MIC active NEVER mutes ring/voice during call_session_active, and call connect flushes ring_bus! */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 100000ULL;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_test_focus_state(au, 1, 0);
        iccoa_audio_on_vehicle_active_conn(au, 167);
        iccoa_audio_set_call_session_active(au, true);
        CHECK(iccoa_audio_mic_start(au, 16000, 1, NULL, NULL) == 0);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_RING, true);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_NOTIFICATION, true);

        /* 40ms @ 16kHz = 640 frames -> 1920 frames @ 48kHz per stream */
        int16_t ring16[640];
        int16_t notif16[640];
        int16_t voice_zero[640 * 2];
        for (int i = 0; i < 640; i++) {
            ring16[i]  = 8000;
            notif16[i] = 2000;
        }
        memset(voice_zero, 0, sizeof(voice_zero));

        int16_t pull_buf[1920 * 2];
        int exp_mix = ((8000 * ICCOA_AUDIO_GAIN_CALL_RING_Q8) >> 8)
                    + ((2000 * ICCOA_AUDIO_GAIN_CALL_PROMPT_Q8) >> 8);
        for (int p = 0; p < 20; p++) {
            env.now_ms += 40ULL;
            CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) >= 1918);
            CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_NOTIFICATION, 16000, 1, notif16, 640u) >= 1918);
            CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, voice_zero, 640u) >= 1918);

            /* Pull exactly 1.00x (1920 frames = 40ms) per tick; all 3 buses stay bounded at ~0..2 frames! */
            CHECK(iccoa_audio_mixer_pull(au, pull_buf, 1920u) == 1920u);
            if (p >= 1) {
                /* Verify continuous parallel amplitude mix across entire 40ms frame (NO silent 1/3 slices!) */
                CHECK(pull_buf[200]  >= exp_mix - 6 && pull_buf[200]  <= exp_mix + 6);
                CHECK(pull_buf[1920] >= exp_mix - 6 && pull_buf[1920] <= exp_mix + 6);
                CHECK(pull_buf[3600] >= exp_mix - 6 && pull_buf[3600] <= exp_mix + 6);
            }
        }
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ring_drops == 0u);
        CHECK(ast.voice_buffered_frames < 32u && ast.ring_buffered_frames < 32u && ast.prompt_buffered_frames < 32u);
        CHECK(ast.call_first_nz_ms == 0u); /* voice was all-zero during ringing */

        /* Answer call using EXACT real S26U timing: type=4 START is STILL active (type=4 STOP
         * arrives +213ms later!). Push 1 ring packet, then on_call_connected + type=2 START BEFORE
         * type=4 STOP -> MUST clear bit 4, flush ring_bus, AND drop every trailing type=4 packet! */
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) >= 1918);
        iccoa_audio_on_call_connected(au);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_MODEM_CALL, true);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ring_buffered_frames == 0u);

        /* Trailing RING packets arriving during the +213ms window BEFORE type=4 STOP MUST be dropped! */
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) == 0);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) == 0);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ring_buffered_frames == 0u);

        /* Late type=4 STOP arrives +213ms later (clean no-op), and a NEW 2nd-call type=4 START re-enables ring! */
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_RING, false);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) == 0);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_RING, true);
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_RING, 16000, 1, ring16, 640u) >= 1918);
        iccoa_audio_set_stream_state(au, ICCOA_AUDIO_STREAM_RING, false);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ring_buffered_frames == 0u);

        /* First non-zero spoken voice frame -> recorded in call_first_nz_ms/peak and output cleanly! */
        int16_t voice_live[640 * 2];
        for (int i = 0; i < 640 * 2; i++) voice_live[i] = 12000;
        env.now_ms += 40ULL;
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, voice_live, 640u) >= 1918);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.call_first_nz_ms == env.now_ms && ast.call_first_nz_peak == 12000);
        CHECK(iccoa_audio_mixer_pull(au, pull_buf, 1920u) == 1920u);
        int exp_voice = (12000 * ICCOA_AUDIO_GAIN_CALL_OV_Q8) >> 8;
        CHECK(pull_buf[1000] >= exp_voice - 6 && pull_buf[1000] <= exp_voice + 6);
        iccoa_audio_mic_stop(au);
        iccoa_audio_destroy(au);
    }

    /* 11b. P0 Phenomenon C2: 60ms call prebuf & anti-drain first burst cushion for 40ms packets */
    {
        CHECK(ICCOA_AUDIO_PREBUF_CALL_FRAMES == 2880u);
        CHECK(ICCOA_AUDIO_PREBUF_CALL_WAIT_MS == 65u);
        CHECK(iccoa_audio_calc_prebuf_frames(true) == 2880u);
        CHECK(iccoa_audio_calc_prebuf_frames(false) == 5760u);
        /* Low-lat call/ring: NEVER drain a single 40ms (1920) packet to 0 -> leaves >=960 cushion! */
        CHECK(iccoa_audio_calc_burst_frames(1920u, true) == 960u);
        CHECK(iccoa_audio_calc_burst_frames(2880u, true) == 1920u);
        CHECK(iccoa_audio_calc_burst_frames(3840u, true) == 1920u);
        /* Pure music keeps 60ms (2880) startup prime when prebuf >= 3840 */
        CHECK(iccoa_audio_calc_burst_frames(3840u, false) == 2880u);
        CHECK(iccoa_audio_is_hfp_conn(174) == true);
    }

    /* 11c. P0 Phenomenon A: Default Mode A (NO TEL6/168!) + Session HFP yield on foreground entry +
     *      call-edge immediate HFP yield (without waiting for 3 PCM frames) + 100% session HFP restore! */
    {
        v19_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 200000ULL;
        env.hfp_active = 1;
        env.yield_clears_hfp = 1;
        env.ms_ent_src_val = 9;
        iccoa_audio_focus_hooks_t hooks = { v19_mock_http_get, v19_mock_now_ms, v19_mock_sleep_ms, &env };

        /* Default audio ctx has use_tel6 disabled (Mode A MPL8/167 default!) */
        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v19_mock_read_ms_ent, &env);

        /* Step 1: Session foreground entry calls :6035/audio/hfp_yield?mode=session (0 TEL6 probes!) */
        iccoa_audio_session_hfp_yield(au);
        iccoa_audio_drive_session_hfp_yield_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.session_hfp_yielded == 1 && env.hfp_yield_calls == 1 && env.tel_probe_calls == 0);

        /* Step 2: Simulate user manually reconnecting BT -> HFP 104 preempts during outgoing call!
         * Even with focus_want==0 and ZERO type=2 PCM frames yet, call_session_active=1 immediately
         * triggers Mode A HFP yield (ZERO calls to /audio/focus?conn=168!) and activates MPL8/167! */
        env.hfp_active = 1;
        iccoa_audio_focus_end(au);
        iccoa_audio_drive_focus_end_sync(au);
        iccoa_audio_on_vehicle_active_conn(au, 104);
        iccoa_audio_set_call_session_active(au, true);
        iccoa_audio_drive_tel_probe_sync(au);

        iccoa_audio_get_stats(au, &ast);
        CHECK(env.tel_probe_calls == 0); /* NEVER touched silent TEL6/168! */
        CHECK(env.hfp_yield_calls == 2);
        CHECK(ast.tel_focus_held == 0 && ast.phone_call_active == 0);
        CHECK(ast.focus_want == 1 && ast.call_route_mode == ICCOA_CALL_ROUTE_USB_DUPLEX);

        /* Voice PCM flows straight into Mode A MPL8/167! */
        int16_t call_st[160 * 2];
        for (int i = 0; i < 160 * 2; i++) call_st[i] = 10000;
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_MODEM_CALL, 16000, 2, call_st, 160u) >= 478);

        /* Single call hangup keeps session_hfp_yielded==1 (does not drop guard before next call!) */
        iccoa_audio_on_call_ended(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.session_hfp_yielded == 1 && env.hfp_restore_calls == 0);

        /* Session disconnect / CarPlay yield / power-off -> 100% restores BT HFP! */
        iccoa_audio_session_hfp_restore(au);
        iccoa_audio_drive_hfp_restore_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.session_hfp_yielded == 0 && ast.tel_hfp_yielded == 0 && env.hfp_restore_calls == 1);
        iccoa_audio_destroy(au);
    }

    g_tests_passed++;
    printf("  [PASS] v1.9.1 3-sub-bus parallel mix, 60ms prebuf/burst cushion & Mode A default + session HFP!\n");
}

typedef struct {
    uint64_t now_ms;
    int      ms_ent_val;
    int      ms_ent_reads;
    int      active_conn;
    int      ent_conn;
    int      force_rel_calls;
    int      force_rel_112_calls;
    int      focus_167_calls;
    int      focus_156_calls;
    int      hfp_yield_calls;
    int      hfp_restore_calls;
    int      heal_sets_ms9;
    int      hfp_noop_armed;
} v192_mock_env_t;

static uint64_t v192_mock_now_ms(void *u) {
    return ((v192_mock_env_t *)u)->now_ms;
}

static void v192_mock_sleep_ms(void *u, uint32_t ms) {
    ((v192_mock_env_t *)u)->now_ms += (uint64_t)ms;
}

static int v192_mock_read_ms_ent(void *u, int *src, int *dst) {
    v192_mock_env_t *e = (v192_mock_env_t *)u;
    e->ms_ent_reads++;
    if (src) *src = e->ms_ent_val;
    if (dst) *dst = (e->ms_ent_val > 0) ? 1 : 0;
    return 0;
}

static int v192_mock_http_get(void *u, int port, const char *path,
                              char *out, size_t cap, int timeout_ms) {
    (void)timeout_ms;
    v192_mock_env_t *e = (v192_mock_env_t *)u;
    if (strstr(path, "/audio/force_release") != NULL) {
        e->force_rel_calls++;
        if (port == ICCOA_AUDIO_FOCUS_PORT_FALLBACK && strstr(path, "conn=112") != NULL) {
            e->force_rel_112_calls++;
            e->active_conn = 167;
            e->ent_conn = 167;
            if (e->heal_sets_ms9) e->ms_ent_val = 9;
            snprintf(out, cap,
                     "OK: force_released=112 cleared=true prevActive=112 active=167 ent=167 heldMs=15000");
            return 200;
        }
        return 400;
    }
    if (strstr(path, "/audio/focus?conn=167") != NULL) {
        e->focus_167_calls++;
        if (e->active_conn == 112) {
            snprintf(out, cap,
                     "OK: conn=167 ev=pauseConn(167) err=0 confirmed=true prevEnt=21 active=112 ent=167 amAvail=3");
        } else if (e->active_conn == 8) {
            snprintf(out, cap,
                     "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true prevEnt=21 active=8 ent=167 amAvail=3");
        } else {
            if (e->focus_167_calls >= 2) e->ms_ent_val = 9;
            snprintf(out, cap,
                     "OK: conn=167 ev=fadedIn(167) err=0 confirmed=true prevEnt=21 active=167 ent=167 amAvail=3");
        }
        return 200;
    }
    if (strstr(path, "/audio/focus?conn=156") != NULL) {
        e->focus_156_calls++;
        snprintf(out, cap, "OK: conn=156 ev=fadedIn(156) err=0 confirmed=true active=156 ent=156");
        return 200;
    }
    if (strstr(path, "/audio/hfp_yield?mode=session") != NULL) {
        e->hfp_yield_calls++;
        if (e->hfp_noop_armed) {
            snprintf(out, cap,
                     "OK: yielded=noop cleared=true mode=session method=none armed=true active=20 ent=20");
        } else {
            snprintf(out, cap,
                     "OK: yielded=true cleared=true mode=session method=bt armed=true active=20 ent=20");
        }
        return 200;
    }
    if (strstr(path, "/audio/hfp_restore") != NULL) {
        e->hfp_restore_calls++;
        snprintf(out, cap, "OK: restored=false reason=not_yielded disarmed=true active=20 ent=20");
        return 200;
    }
    return -1;
}

static void test_v192_stuck_112_ms_ent_self_heal_and_armed_hfp_restore(void) {
    printf("[TEST 12] v1.9.2 Stuck conn=112 Self-Heal, Periodic MS_ENT Re-Verify, Stolen-Ent Telemetry & Armed HFP Restore...\n");

    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;

    /* 12a. Exact fault replay: focus gets ev=pauseConn(167) active=112 ent=167 with ms_ent=0 ->
     *      keeps MPL8/167 (0 degrade to 156!), rechecks MS_ENT every 2s without premature release
     *      during 0..14s, then at >=15s auto-calls :6035/audio/force_release?conn=112 and restores ms_ent=9! */
    {
        v192_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 300000ULL;
        env.active_conn = 112;
        env.ent_conn = 167;
        env.ms_ent_val = 0;
        env.heal_sets_ms9 = 1;
        iccoa_audio_focus_hooks_t hooks = { v192_mock_http_get, v192_mock_now_ms, v192_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v192_mock_read_ms_ent, &env);
        iccoa_audio_set_no_ann_heal_path(au, "build/host/test_no_ann_heal.absent");

        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);

        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && strcmp(ast.dev_name, "/dev/snd/MPL8") == 0);
        CHECK(ast.ms_ent_src == 0 && ast.ms_ent_verify_pending == 1 && ast.veh_active_conn == 112);
        CHECK(env.focus_156_calls == 0 && env.force_rel_calls == 0);

        /* Advance through +2s, +6s, +14s: periodic MS_ENT checks fire, ZERO premature force_release! */
        int reads_after_acq = env.ms_ent_reads;
        env.now_ms = 302500ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        CHECK(env.ms_ent_reads > reads_after_acq && env.force_rel_calls == 0);

        env.now_ms = 314500ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        CHECK(env.force_rel_calls == 0);

        /* At +15.0s: stuck conn=112 triggers :6035/audio/force_release?conn=112 -> ms_ent=9 recovered! */
        env.now_ms = 315000ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(env.force_rel_112_calls == 1 && env.focus_156_calls == 0);
        CHECK(ast.stuck_ann_heals == 1u && ast.ms_ent_src == 9 && ast.ms_ent_verify_pending == 0);
        CHECK(ast.veh_active_conn == 167 && ast.focus_held == 1);
        iccoa_audio_destroy(au);
    }

    /* 12b. Escape flag /tmp/iccoa_no_ann_heal suppresses conn=112 heal; MUTE_USER(8) NEVER force-released! */
    {
        const char *no_heal_flag = "build/host/test_no_ann_heal.tmp";
        FILE *fp = fopen(no_heal_flag, "wb");
        CHECK(fp != NULL);
        fputs("1\n", fp);
        fclose(fp);

        v192_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 400000ULL;
        env.active_conn = 112;
        env.ent_conn = 167;
        env.ms_ent_val = 0;
        iccoa_audio_focus_hooks_t hooks = { v192_mock_http_get, v192_mock_now_ms, v192_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v192_mock_read_ms_ent, &env);
        iccoa_audio_set_no_ann_heal_path(au, no_heal_flag);

        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);
        env.now_ms = 420000ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        CHECK(env.force_rel_calls == 0);
        (void)remove(no_heal_flag);

        /* Switch vehicle active_conn to MUTE_USER (8) -> NEVER force-released or self-healed! */
        iccoa_audio_on_vehicle_audio_state(au, 8, 167);
        env.now_ms = 480000ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.user_muted == 1 && env.force_rel_calls == 0 && ast.ms_ent_heals == 0u);
        iccoa_audio_destroy(au);
    }

    /* 12c. active==167 yet MS_ENT==0 persists for 3 periodic checks (~6s) -> in-place MPL8/167 self-heal! */
    {
        v192_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 500000ULL;
        env.active_conn = 167;
        env.ent_conn = 167;
        env.ms_ent_val = 0; /* stays 0 on first focus acquire! */
        iccoa_audio_focus_hooks_t hooks = { v192_mock_http_get, v192_mock_now_ms, v192_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);
        iccoa_audio_set_ms_ent_hook(au, v192_mock_read_ms_ent, &env);
        iccoa_audio_focus_begin(au);
        iccoa_audio_drive_focus_begin_sync(au);

        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.ms_ent_src == 0 && ast.ms_ent_verify_pending == 1);
        CHECK(env.focus_156_calls == 0);

        /* Periodic check #2 (+2s -> streak=2), #3 (+4s -> streak=3 -> triggers in-place focus reacquire!) */
        env.now_ms += 2500ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.ms_ent_heals == 0u);

        env.now_ms += 2500ULL;
        iccoa_audio_tick(au, env.now_ms);
        iccoa_audio_drive_self_heal_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ms_ent_heals == 1u && ast.focus_held == 0 && env.focus_156_calls == 0);

        /* Worker executes in-place MPL8/167 re-acquire -> mock sets MS_ENT=9 on 2nd focus! */
        iccoa_audio_drive_focus_begin_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.focus_held == 1 && ast.active_conn == 167 && ast.ms_ent_src == 9 && ast.ms_ent_verify_pending == 0);
        CHECK(env.focus_167_calls == 2 && env.focus_156_calls == 0);

        /* 12d. External entertainment theft (BT conn=21 takes ent=21) -> MS_ENT refreshes honestly (no stale 9!) */
        env.ms_ent_val = 2;
        iccoa_audio_on_vehicle_audio_state(au, 21, 21);
        iccoa_audio_drive_self_heal_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.ms_ent_src == 2 && ast.veh_active_conn == 21 && ast.veh_active_ent_conn == 21);
        CHECK(ast.ms_ent_verify_pending == 0); /* does not fight external source */
        iccoa_audio_destroy(au);
    }

    /* 12e. Session HFP yield noop + armed=true -> MUST call /audio/hfp_restore on exit to disarm/restore! */
    {
        v192_mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.now_ms = 600000ULL;
        env.hfp_noop_armed = 1;
        iccoa_audio_focus_hooks_t hooks = { v192_mock_http_get, v192_mock_now_ms, v192_mock_sleep_ms, &env };

        iccoa_audio_t *au = iccoa_audio_create(&acfg);
        CHECK(au != NULL);
        iccoa_audio_set_focus_hooks(au, &hooks);

        iccoa_audio_session_hfp_yield(au);
        iccoa_audio_drive_session_hfp_yield_sync(au);
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.session_hfp_yielded == 0 && ast.session_hfp_armed == 1 && env.hfp_yield_calls == 1);

        iccoa_audio_session_hfp_restore(au);
        iccoa_audio_drive_hfp_restore_sync(au);
        iccoa_audio_get_stats(au, &ast);
        CHECK(ast.session_hfp_armed == 0 && env.hfp_restore_calls == 1);
        iccoa_audio_destroy(au);
    }

    g_tests_passed++;
    printf("  [PASS] v1.9.2 stuck conn=112 self-heal, periodic MS_ENT re-verify, stolen-ent honesty & armed HFP restore!\n");
}

static void test_v207_wireless_jitter_buffer_underrun_and_lockfree_faad2(void) {
    printf("[TEST 13] v2.0.7 Wireless 200/320/520ms Jitter Buffer, Wired Zero-Regression, Underrun Re-Prebuf & Lock-Free FAAD2...\n");

    /* 13a. Ring capacity & prebuffer/burst policy checks (wired vs wireless) */
    CHECK(ICCOA_AUDIO_RING_CAP_FRAMES == 32768u);
    /* Wired v2.0.10 anti-burst cushion: 120ms prebuf, 130ms wait, 60ms burst leaving 60ms cushion */
    CHECK(iccoa_audio_calc_prebuf_frames_mode(false, false) == 5760u);
    CHECK(iccoa_audio_calc_prebuf_wait_ms(false, false) == 130u);
    CHECK(iccoa_audio_calc_burst_frames_mode(5760u, false, false) == 2880u);
    /* Wireless 200ms prebuf, 240ms wait, <=80ms burst leaving >=120ms cushion in ring */
    CHECK(iccoa_audio_calc_prebuf_frames_mode(false, true) == 9600u);
    CHECK(iccoa_audio_calc_prebuf_wait_ms(false, true) == 240u);
    size_t wl_burst = iccoa_audio_calc_burst_frames_mode(9600u, false, true);
    CHECK(wl_burst == 3840u && (9600u - wl_burst) >= 5760u);
    /* Low-lat call/overlay stays 60ms/65ms/<=40ms in both wired & wireless */
    CHECK(iccoa_audio_calc_prebuf_frames_mode(true, true) == 2880u);
    CHECK(iccoa_audio_calc_prebuf_wait_ms(true, true) == 65u);
    CHECK(iccoa_audio_calc_burst_frames_mode(2880u, true, true) == 1920u);

    /* 13b. ALSA underrun / EPIPE forced re-prebuf predicate */
    CHECK(iccoa_audio_should_reprebuf_on_underrun(true, 0) == true);
    CHECK(iccoa_audio_should_reprebuf_on_underrun(false, EPIPE) == true);
    CHECK(iccoa_audio_should_reprebuf_on_underrun(false, EAGAIN) == false);

    /* 13c. Wired watermark verification: HIGH_WM=220ms(10560), HARD_MAX=450ms(21600)->snap to 120ms(5760) */
    iccoa_audio_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.start_worker = 0;
    iccoa_audio_t *au = iccoa_audio_create(&acfg);
    CHECK(au != NULL);
    CHECK(iccoa_audio_is_wireless_mode(au) == false);

    static int16_t pcm48_chunk[1000 * 2];
    for (size_t i = 0; i < 1000u; i++) {
        pcm48_chunk[i * 2u]      = 1200;
        pcm48_chunk[i * 2u + 1u] = -1200;
    }
    /* Push 11000 frames (>220ms wired HIGH_WM) -> single mixer_pull trims 1 frame */
    for (int k = 0; k < 11; k++) {
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm48_chunk, 1000u) == 1000);
    }
    int16_t pull_out[960 * 2];
    iccoa_audio_stats_t st;
    (void)iccoa_audio_mixer_pull(au, pull_out, 100u);
    iccoa_audio_get_stats(au, &st);
    CHECK(st.drift_trims == 1u && st.ring_drops == 0u && st.wireless_mode == 0);

    /* Push past 21600 (450ms wired HARD_MAX) -> snaps back to 120ms (5760) with ring_drops++ */
    for (int k = 0; k < 12; k++) {
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm48_chunk, 1000u) == 1000);
    }
    iccoa_audio_get_stats(au, &st);
    CHECK(st.ring_drops >= 1u && st.music_buffered_frames <= 6760u);

    /* 13d. Wireless watermark verification: TARGET=200ms(9600), HIGH=320ms(15360), HARD_MAX=520ms(24960) */
    iccoa_audio_flush(au);
    iccoa_audio_set_wireless_mode(au, true);
    CHECK(iccoa_audio_is_wireless_mode(au) == true);
    iccoa_audio_get_stats(au, &st);
    uint64_t drops0 = st.ring_drops;
    uint64_t trims0 = st.drift_trims;
    CHECK(st.wireless_mode == 1);

    /* Push 15000 frames (312.5ms: > wired 300ms HARD_MAX, but <= wireless 320ms HIGH_WM!)
     * MUST NOT drop AND MUST NOT drift-trim! */
    for (int k = 0; k < 15; k++) {
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm48_chunk, 1000u) == 1000);
    }
    iccoa_audio_get_stats(au, &st);
    CHECK(st.ring_drops == drops0 && st.music_buffered_frames == 15000u);
    (void)iccoa_audio_mixer_pull(au, pull_out, 100u);
    iccoa_audio_get_stats(au, &st);
    CHECK(st.drift_trims == trims0 && st.music_buffered_frames == 14900u);

    /* Push +2000 -> 16900 (> 320ms HIGH_WM=15360, <= 520ms HARD_MAX=24960) -> 0 drops, 1 drift trim */
    for (int k = 0; k < 2; k++) {
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm48_chunk, 1000u) == 1000);
    }
    iccoa_audio_get_stats(au, &st);
    CHECK(st.ring_drops == drops0 && st.music_buffered_frames == 16900u);
    (void)iccoa_audio_mixer_pull(au, pull_out, 100u);
    iccoa_audio_get_stats(au, &st);
    CHECK(st.drift_trims == trims0 + 1u);

    /* Push +9000 -> crosses 24960 (520ms HARD_MAX) -> snaps back to 200ms (9600), ring_drops++ */
    for (int k = 0; k < 9; k++) {
        CHECK(iccoa_audio_push_media_pcm(au, ICCOA_AUDIO_STREAM_CAST_MUSIC, 48000, 2, pcm48_chunk, 1000u) == 1000);
    }
    iccoa_audio_get_stats(au, &st);
    CHECK(st.ring_drops == drops0 + 1u && st.music_buffered_frames >= 9600u && st.music_buffered_frames <= 10600u);

    /* Switch back to wired mode cleanly */
    iccoa_audio_set_wireless_mode(au, false);
    CHECK(iccoa_audio_is_wireless_mode(au) == false);
    iccoa_audio_destroy(au);

    g_tests_passed++;
    printf("  [PASS] v2.0.7 wireless 200/320/520ms jitter buffer, wired zero-regression & underrun re-prebuf verified!\n");
}

static void test_v2015_mic_aes_echo_suppressor_and_limiter(void) {
    printf("[TEST 14] v2.0.15 Mode A MIC software AES (echo suppress, double-talk, quiet, soft limiter)...\n");

    int16_t blk[320];
    int gain_q8 = ICCOA_AUDIO_MIC_AES_QUIET_Q8;

    /* 1. Pure far-end echo (far=14000, near=5000 < 0.65*14000+1600=10700): converges to ~10/256 (-28dB) */
    for (int k = 0; k < 20; k++) {
        for (size_t i = 0; i < 320u; i++) blk[i] = (i & 1u) ? -5000 : 5000;
        (void)iccoa_audio_apply_mic_aes(blk, 320u, 14000, &gain_q8);
    }
    CHECK(gain_q8 <= 12);
    int16_t peak_echo = (blk[319] < 0) ? (int16_t)(-blk[319]) : blk[319];
    CHECK(peak_echo <= 260); /* >= 25dB attenuation of far-end echo */

    /* 2. Double-talk (far=10000, near=16000 >= 0.65*10000+1600=8100): ramps up toward 115/256 */
    for (int k = 0; k < 25; k++) {
        for (size_t i = 0; i < 320u; i++) blk[i] = (i & 1u) ? -16000 : 16000;
        (void)iccoa_audio_apply_mic_aes(blk, 320u, 10000, &gain_q8);
    }
    CHECK(gain_q8 >= 100 && gain_q8 <= 120);

    /* 3. Quiet far-end (far=0): smoothly recovers to 192/256 & soft-limits 30000 peak <= 24000 */
    for (int k = 0; k < 40; k++) {
        for (size_t i = 0; i < 320u; i++) blk[i] = (i & 1u) ? -30000 : 30000;
        (void)iccoa_audio_apply_mic_aes(blk, 320u, 0, &gain_q8);
    }
    CHECK(gain_q8 >= 185 && gain_q8 <= 195);
    int16_t peak_lim = 0;
    for (size_t i = 0; i < 320u; i++) {
        int16_t a = (blk[i] < 0) ? (int16_t)(-blk[i]) : blk[i];
        if (a > peak_lim) peak_lim = a;
    }
    CHECK(peak_lim <= 24000 && peak_lim >= 19000);

    g_tests_passed++;
    printf("  [PASS] v2.0.15 MIC AES echo suppression (>=25dB), double-talk & soft limiter verified!\n");
}

int main(void) {
    printf("=== touareg-iccoa v1.9.3 AV/HMI Unit & Integration Test Suite ===\n");
    test_mpegts_pat_pmt_and_streaming_video_aud();
    test_mpegts_multi_adts_pes_and_faad2_decode();
    test_audio_mixer_resample_ducking_saturation_and_drift();
    test_vehicle_status_udp_and_hud_interlock();
    test_v13_av_pipeline_regressions();
    test_v15_mpegts_150ms_idle_loss_and_audio_pairing();
    test_v16_audio_focus_state_machine_and_vehicle_status_diff();
    test_v171_audio_focus_port_fallback_6030_to_6035();
    test_v18_call_duplex_tel6_ms_ent_and_mic_reuse();
    test_v19_call_hfp_yield_and_boot_retry();
    test_v191_three_bus_mix_mode_a_default_and_session_hfp();
    test_v192_stuck_112_ms_ent_self_heal_and_armed_hfp_restore();
    test_v207_wireless_jitter_buffer_underrun_and_lockfree_faad2();
    test_v2015_mic_aes_echo_suppressor_and_limiter();
    printf("\nALL %d/14 TEST SUITES PASSED 100%%!\n", g_tests_passed);
    return 0;
}
