/**
 * @file test_cluster_shm.c
 * @brief Comprehensive v1.7 host unit & integration test suite for:
 *   1. SHM V2 binary contract (2,097,184 B, magic="H264", ext_magic="SEQ2", write_begin,
 *      reserved[0]=0x49430000|(brand_id<<8)|2, reserved[1]=pid, 24-bit non-zero hb wrap)
 *   2. 2 MiB circular ring wraparound accuracy
 *   3. Cross-fragment Annex-B (00 00 00 01 & 00 00 01) SPS/PPS streaming cache, H.264 SPS
 *      width/height parsing (1664x736 & 1920x1080 cropped), and auto-prepend before IDR
 *   4. 12-byte cl_render ZeroDisplayDelay au_tail flush
 *   5. CarPlay occupancy anti-steal guard (native cl_probe.so SHM, /tmp/cl_status rx=1,
 *      carplay_active) & strict PID-owned SHM ACTIVE clearing (never harms cl_probe.so)
 *   6. Multi-brand domestic ICCOA phone VID whitelist, 30s last_probed_vid cache,
 *      AuthRequest.product_name (PB #11) persistence & iccoa_brand_detect(0..6)
 *   7. L2 audio-silence soft-reset reconnecting=1 6-second grace (heartbeat, timeout, CarPlay abort)
 *   8. /tmp/iccoa_no_cluster, disable_cluster_map & cluster_map.conf hot toggle
 *   9. Wireless CarPlay arbitration (/tmp/cl_status + fresh/stale /tmp/cluster_cp.state)
 *  10. Session keep_video_in_bg=1 (suppresses NotifyCarToBackground on occlusion while releasing
 *      touch/audio, still sends on power_off/carplay_yield) & /tmp/iccoa_idr_req M13 IDR trigger
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <direct.h>
#include <sys/utime.h>
#else
#include <sys/stat.h>
#include <utime.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"
#include "iccoa_crypto.h"
#include "iccoa_usb_aoa.h"
#include "iccoa_vehicle.h"
#include "iccoa_cluster_shm.h"
#include "iccoa_session.h"

static int g_checks = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
    g_checks++; \
} while (0)

static void write_file_text(const char *path, const char *txt) {
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    size_t n = strlen(txt);
    if (n > 0u) {
        CHECK(fwrite(txt, 1, n, fp) == n);
    }
    fclose(fp);
}

static size_t read_file_text(const char *path, char *buf, size_t cap) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (cap > 0u) buf[0] = '\0';
        return 0u;
    }
    size_t n = fread(buf, 1, cap - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    return n;
}

static void set_file_age_sec(const char *path, int age_sec) {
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

static void ensure_build_dir(void) {
#ifdef _WIN32
    (void)_mkdir("build");
#else
    (void)mkdir("build", 0755);
#endif
}

/* ============================================================================
 * Helper: Minimal H.264 SPS RBSP BitWriter (generates genuine ITU-T H.264 SPS)
 * ============================================================================ */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   bit_pos;
} bw_t;

static void bw_put_bit(bw_t *bw, uint32_t b) {
    size_t byte_i = bw->bit_pos >> 3;
    CHECK(byte_i < bw->cap);
    if ((bw->bit_pos & 7u) == 0u) bw->buf[byte_i] = 0u;
    if (b & 1u) {
        bw->buf[byte_i] |= (uint8_t)(1u << (7u - (bw->bit_pos & 7u)));
    }
    bw->bit_pos++;
}

static void bw_put_bits(bw_t *bw, uint32_t val, unsigned n) {
    for (unsigned i = n; i > 0u; i--) {
        bw_put_bit(bw, (val >> (i - 1u)) & 1u);
    }
}

static void bw_put_ue(bw_t *bw, uint32_t val) {
    uint32_t code = val + 1u;
    unsigned bits = 0u;
    for (uint32_t t = code; t > 0u; t >>= 1) bits++;
    for (unsigned i = 1u; i < bits; i++) bw_put_bit(bw, 0u);
    bw_put_bits(bw, code, bits);
}

static size_t build_test_sps_nal(uint8_t *out, size_t cap,
                                 uint8_t profile_idc,
                                 uint32_t width, uint32_t height) {
    uint32_t mb_w = (width + 15u) / 16u;
    uint32_t mb_h = (height + 15u) / 16u;
    uint32_t crop_r = (mb_w * 16u - width) / 2u;
    uint32_t crop_b = (mb_h * 16u - height) / 2u;

    uint8_t rbsp[64];
    memset(rbsp, 0, sizeof(rbsp));
    bw_t bw = { rbsp, sizeof(rbsp), 0u };
    bw_put_bits(&bw, profile_idc, 8u);
    bw_put_bits(&bw, 0x00u, 8u);  /* constraint flags */
    bw_put_bits(&bw, 32u, 8u);    /* level 3.2 */
    bw_put_ue(&bw, 0u);           /* sps_id */
    if (profile_idc == 100u) {
        bw_put_ue(&bw, 1u);       /* chroma_format_idc = 4:2:0 */
        bw_put_ue(&bw, 0u);       /* bit_depth_luma_minus8 */
        bw_put_ue(&bw, 0u);       /* bit_depth_chroma_minus8 */
        bw_put_bit(&bw, 0u);      /* qpprime_y_zero_transform_bypass_flag */
        bw_put_bit(&bw, 0u);      /* seq_scaling_matrix_present_flag */
    }
    bw_put_ue(&bw, 0u);           /* log2_max_frame_num_minus4 */
    bw_put_ue(&bw, 0u);           /* pic_order_cnt_type */
    bw_put_ue(&bw, 0u);           /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_put_ue(&bw, 1u);           /* max_num_ref_frames */
    bw_put_bit(&bw, 0u);          /* gaps_in_frame_num_value_allowed_flag */
    bw_put_ue(&bw, mb_w - 1u);    /* pic_width_in_mbs_minus1 */
    bw_put_ue(&bw, mb_h - 1u);    /* pic_height_in_map_units_minus1 */
    bw_put_bit(&bw, 1u);          /* frame_mbs_only_flag = 1 */
    bw_put_bit(&bw, 1u);          /* direct_8x8_inference_flag */
    if (crop_r > 0u || crop_b > 0u) {
        bw_put_bit(&bw, 1u);      /* frame_cropping_flag = 1 */
        bw_put_ue(&bw, 0u);       /* left */
        bw_put_ue(&bw, crop_r);   /* right */
        bw_put_ue(&bw, 0u);       /* top */
        bw_put_ue(&bw, crop_b);   /* bottom */
    } else {
        bw_put_bit(&bw, 0u);      /* frame_cropping_flag = 0 */
    }
    bw_put_bit(&bw, 0u);          /* vui_parameters_present_flag */
    bw_put_bit(&bw, 1u);          /* rbsp_stop_one_bit */

    size_t rlen = (bw.bit_pos + 7u) / 8u;
    CHECK(1u + rlen * 2u <= cap);
    size_t olen = 0u;
    out[olen++] = 0x67u; /* NAL type 7 (SPS) */
    unsigned z = 0u;
    for (size_t i = 0u; i < rlen; i++) {
        if (z == 2u && rbsp[i] <= 0x03u) {
            out[olen++] = 0x03u; /* emulation prevention byte */
            z = 0u;
        }
        out[olen++] = rbsp[i];
        z = (rbsp[i] == 0x00u) ? (z + 1u) : 0u;
    }
    return olen;
}

static void read_ring_slice(const cluster_h264_shm_t *shm, uint32_t start_total, size_t len, uint8_t *out) {
    uint32_t pos = start_total & CLUSTER_RING_MASK;
    size_t first = (size_t)(CLUSTER_RING_SIZE - pos);
    if (first >= len) {
        memcpy(out, &shm->ring[pos], len);
    } else {
        memcpy(out, &shm->ring[pos], first);
        memcpy(out + first, &shm->ring[0], len - first);
    }
}

static iccoa_cluster_shm_config_t make_isolated_cfg(const char *tag,
                                                    char *p_state,
                                                    char *p_clst,
                                                    char *p_nocl,
                                                    char *p_dis,
                                                    char *p_capp,
                                                    char *p_cper,
                                                    char *p_ctmp) {
    ensure_build_dir();
    snprintf(p_state, 128, "build/test_cl_%s_source.state", tag);
    snprintf(p_clst,  128, "build/test_cl_%s_cl_status",    tag);
    snprintf(p_nocl,  128, "build/test_cl_%s_no_cluster",   tag);
    snprintf(p_dis,   128, "build/test_cl_%s_disable",      tag);
    snprintf(p_capp,  128, "build/test_cl_%s_app.conf",     tag);
    snprintf(p_cper,  128, "build/test_cl_%s_per.conf",     tag);
    snprintf(p_ctmp,  128, "build/test_cl_%s_tmp.conf",     tag);
    remove(p_state); remove(p_clst); remove(p_nocl); remove(p_dis);
    remove(p_capp);  remove(p_cper); remove(p_ctmp);

    iccoa_cluster_shm_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.state_path           = p_state;
    cfg.cl_status_path       = p_clst;
    cfg.no_cluster_path      = p_nocl;
    cfg.disable_file_path    = p_dis;
    cfg.conf_app_path        = p_capp;
    cfg.conf_persist_path    = p_cper;
    cfg.conf_tmp_path        = p_ctmp;
    cfg.disable_castd_notify = true;
    cfg.self_pid_override    = 42424u;
    return cfg;
}

/* ============================================================================
 * Test 1: SHM V2 Header, write_begin, 2 MiB Wraparound, Cross-Fragment SPS/PPS & 12B au_tail
 * ============================================================================ */

static void test_shm_v2_ring_wrap_sps_pps_and_au_tail(void) {
    printf("[TEST 1] SHM V2 write_begin, 2 MiB wraparound, cross-fragment SPS/PPS & 12B au_tail...\n");

    char p_state[128], p_clst[128], p_nocl[128], p_dis[128], p_capp[128], p_cper[128], p_ctmp[128];
    iccoa_cluster_shm_config_t cfg = make_isolated_cfg("t1", p_state, p_clst, p_nocl, p_dis, p_capp, p_cper, p_ctmp);

    uint8_t *mem = (uint8_t *)calloc(1, CLUSTER_SHM_V2_SIZE);
    CHECK(mem != NULL);
    cluster_h264_shm_t *shm = (cluster_h264_shm_t *)mem;
    cluster_h264_shm_ext_t *ext = (cluster_h264_shm_ext_t *)(mem + CLUSTER_SHM_BASE_SIZE);

    iccoa_cluster_shm_t *cl = iccoa_cluster_shm_create(&cfg);
    CHECK(cl != NULL);
    CHECK(iccoa_cluster_shm_attach_mem(cl, mem, CLUSTER_SHM_V2_SIZE, 42424u) == ICCOA_OK);

    iccoa_cluster_shm_set_peer_info(cl, ICCOA_BRAND_SAMSUNG, "SM-S9480", "m3qzhx", 0x04E8u);
    CHECK(iccoa_cluster_shm_activate(cl, 1000u, false) == true);

    /* Verify exact V2 header & metadata contract */
    CHECK(shm->magic == CLUSTER_SHM_MAGIC);
    CHECK(ext->ext_magic == CLUSTER_SHM_EXT_MAGIC);
    CHECK(ext->reserved[0] == (0x49430000u | (1u << 8) | 2u));
    CHECK(ext->reserved[1] == 42424u);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_EXT_V2) == 2u);
    CHECK(((shm->flags & CLUSTER_SHM_SRC_MASK) >> CLUSTER_SHM_SRC_SHIFT) == CLUSTER_SHM_SRC_ICCOA);
    CHECK((shm->flags >> 8) == 1u);

    /* Build genuine H.264 1664x736 SPS + PPS + IDR stream */
    uint8_t sps1664[64];
    size_t sps1664_len = build_test_sps_nal(sps1664, sizeof(sps1664), 100u, 1664u, 736u);
    uint32_t pw = 0u, ph = 0u;
    CHECK(iccoa_cluster_parse_sps_dimensions(sps1664, sps1664_len, &pw, &ph));
    CHECK(pw == 1664u && ph == 736u);

    /* Also verify cropped 1920x1080 SPS parsing */
    uint8_t sps1080[64];
    size_t sps1080_len = build_test_sps_nal(sps1080, sizeof(sps1080), 66u, 1920u, 1080u);
    CHECK(iccoa_cluster_parse_sps_dimensions(sps1080, sps1080_len, &pw, &ph));
    CHECK(pw == 1920u && ph == 1080u);

    static const uint8_t pps[] = { 0x68u, 0xEEu, 0x3Cu, 0x80u };
    static const uint8_t idr1[] = { 0x65u, 0x88u, 0x84u, 0x21u, 0xA0u };
    static const uint8_t pfrm[] = { 0x41u, 0x9Au, 0x22u, 0x33u };
    static const uint8_t au_tail_exp[12] = {
        0x00u, 0x00u, 0x00u, 0x01u, 0x09u, 0xE0u,
        0x00u, 0x00u, 0x00u, 0x01u, 0x12u, 0xFFu
    };

    /* AU #1: SPS + PPS + IDR fed 1 byte at a time (extreme fragmentation across start codes!) */
    uint8_t au1[256];
    size_t au1_len = 0u;
    au1[au1_len++] = 0x00; au1[au1_len++] = 0x00; au1[au1_len++] = 0x00; au1[au1_len++] = 0x01;
    memcpy(au1 + au1_len, sps1664, sps1664_len); au1_len += sps1664_len;
    au1[au1_len++] = 0x00; au1[au1_len++] = 0x00; au1[au1_len++] = 0x01; /* 3-byte start code! */
    memcpy(au1 + au1_len, pps, sizeof(pps)); au1_len += sizeof(pps);
    au1[au1_len++] = 0x00; au1[au1_len++] = 0x00; au1[au1_len++] = 0x00; au1[au1_len++] = 0x01;
    memcpy(au1 + au1_len, idr1, sizeof(idr1)); au1_len += sizeof(idr1);

    uint32_t t0 = shm->total_bytes;
    for (size_t i = 0u; i < au1_len; i++) {
        CHECK(iccoa_cluster_shm_feed_bytes(cl, &au1[i], 1u) == 0);
    }
    CHECK(iccoa_cluster_shm_flush_au(cl) == 0);

    uint32_t t1 = shm->total_bytes;
    CHECK(ext->write_begin == t1);
    CHECK(shm->write_pos == (t1 & CLUSTER_RING_MASK));
    /* AU #1 already contained SPS+PPS right before IDR -> zero redundant prepend! */
    iccoa_cluster_shm_stats_t st;
    iccoa_cluster_shm_get_stats(cl, &st);
    CHECK(st.cached_sps_len == sps1664_len);
    CHECK(st.cached_pps_len == sizeof(pps));
    CHECK(st.sps_pps_prepends == 0u);
    CHECK(st.au_flushes == 1u);
    CHECK(st.src_w == 1664u && st.src_h == 736u);
    CHECK((t1 - t0) == au1_len + 12u);

    uint8_t got[512];
    read_ring_slice(shm, t0, t1 - t0, got);
    CHECK(memcmp(got, au1, au1_len) == 0);
    CHECK(memcmp(got + au1_len, au_tail_exp, 12u) == 0);

    /* AU #2: Bare IDR WITHOUT SPS/PPS, split RIGHT across 00 00 | 00 01 | 65! */
    uint32_t t2_start = shm->total_bytes;
    static const uint8_t split_a[] = { 0x00u, 0x00u };
    static const uint8_t split_b[] = { 0x00u, 0x01u };
    CHECK(iccoa_cluster_shm_feed_bytes(cl, split_a, sizeof(split_a)) == 0);
    CHECK(iccoa_cluster_shm_feed_bytes(cl, split_b, sizeof(split_b)) == 0);
    CHECK(iccoa_cluster_shm_feed_bytes(cl, idr1, sizeof(idr1)) == 0);
    CHECK(iccoa_cluster_shm_flush_au(cl) == 0);
    uint32_t t2_end = shm->total_bytes;

    iccoa_cluster_shm_get_stats(cl, &st);
    CHECK(st.sps_pps_prepends == 1u);
    size_t exp_au2 = (4u + sps1664_len) + (4u + sizeof(pps)) + (4u + sizeof(idr1)) + 12u;
    CHECK((t2_end - t2_start) == exp_au2);

    read_ring_slice(shm, t2_start, exp_au2, got);
    size_t off = 0u;
    CHECK(memcmp(got + off, "\x00\x00\x00\x01", 4u) == 0); off += 4u;
    CHECK(memcmp(got + off, sps1664, sps1664_len) == 0);   off += sps1664_len;
    CHECK(memcmp(got + off, "\x00\x00\x00\x01", 4u) == 0); off += 4u;
    CHECK(memcmp(got + off, pps, sizeof(pps)) == 0);       off += sizeof(pps);
    CHECK(memcmp(got + off, "\x00\x00\x00\x01", 4u) == 0); off += 4u;
    CHECK(memcmp(got + off, idr1, sizeof(idr1)) == 0);     off += sizeof(idr1);
    CHECK(memcmp(got + off, au_tail_exp, 12u) == 0);       off += 12u;
    CHECK(off == exp_au2);

    /* AU #3: 2 MiB circular ring wraparound test! Position total_bytes 11 bytes before 2 MiB end */
    uint32_t near_wrap = CLUSTER_RING_SIZE - 11u;
    shm->total_bytes = near_wrap;
    shm->write_pos   = near_wrap;
    ext->write_begin = near_wrap;

    uint8_t wrap_pkt[64];
    size_t wp_len = 0u;
    wrap_pkt[wp_len++] = 0x00; wrap_pkt[wp_len++] = 0x00; wrap_pkt[wp_len++] = 0x00; wrap_pkt[wp_len++] = 0x01;
    memcpy(wrap_pkt + wp_len, pfrm, sizeof(pfrm)); wp_len += sizeof(pfrm);
    for (int i = 0; i < 32; i++) wrap_pkt[wp_len++] = (uint8_t)(0x30 + i);

    CHECK(iccoa_cluster_shm_feed_bytes(cl, wrap_pkt, wp_len) == 0);
    CHECK(iccoa_cluster_shm_flush_au(cl) == 0);

    uint32_t after_wrap = shm->total_bytes;
    CHECK(after_wrap == near_wrap + (uint32_t)(wp_len + 12u));
    CHECK(ext->write_begin == after_wrap);
    CHECK(shm->write_pos == (after_wrap & CLUSTER_RING_MASK));
    CHECK(shm->write_pos < 100u); /* wrapped cleanly past 0! */

    read_ring_slice(shm, near_wrap, wp_len + 12u, got);
    CHECK(memcmp(got, wrap_pkt, wp_len) == 0);
    CHECK(memcmp(got + wp_len, au_tail_exp, 12u) == 0);

    /* Verify /tmp/cluster_source.state contents (flat INI, pure LF) */
    iccoa_cluster_shm_tick(cl, 2500u, false);
    char sbuf[1024];
    CHECK(read_file_text(p_state, sbuf, sizeof(sbuf)) > 0u);
    CHECK(strchr(sbuf, '\r') == NULL);
    CHECK(strstr(sbuf, "source=iccoa\n") != NULL);
    CHECK(strstr(sbuf, "brand=samsung\n") != NULL);
    CHECK(strstr(sbuf, "brand_id=1\n") != NULL);
    CHECK(strstr(sbuf, "model=SM-S9480\n") != NULL);
    CHECK(strstr(sbuf, "product_name=m3qzhx\n") != NULL);
    CHECK(strstr(sbuf, "vid=0x04e8\n") != NULL);
    CHECK(strstr(sbuf, "pid=42424\n") != NULL);
    CHECK(strstr(sbuf, "src_w=1664\n") != NULL);
    CHECK(strstr(sbuf, "src_h=736\n") != NULL);
    CHECK(strstr(sbuf, "fps=30\n") != NULL);
    CHECK(strstr(sbuf, "active=1\n") != NULL);
    CHECK(strstr(sbuf, "reconnecting=0\n") != NULL);
    CHECK(strstr(sbuf, "ts_ms=") != NULL);

    /* Verify 1 Hz heartbeat increments flags >> 8 */
    uint32_t hb_before = shm->flags >> 8;
    iccoa_cluster_shm_tick(cl, 3600u, false);
    uint32_t hb_after = shm->flags >> 8;
    CHECK(hb_after == hb_before + 1u);

    iccoa_cluster_shm_destroy(cl);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);
    CHECK(read_file_text(p_state, sbuf, sizeof(sbuf)) > 0u);
    CHECK(strstr(sbuf, "source=none\n") != NULL);
    CHECK(strstr(sbuf, "active=0\n") != NULL);

    free(mem);
    remove(p_state);
    printf("  [PASS] SHM V2 write_begin, 2 MiB wrap, cross-fragment SPS/PPS & 12B au_tail verified!\n");
}

/* ============================================================================
 * Test 2: CarPlay Anti-Steal Guard & Strict PID-Owned SHM Release
 * ============================================================================ */

static void test_carplay_guard_and_pid_safe_release(void) {
    printf("[TEST 2] CarPlay occupancy guard & PID-owned safe release (never harms cl_probe.so)...\n");

    char p_state[128], p_clst[128], p_nocl[128], p_dis[128], p_capp[128], p_cper[128], p_ctmp[128];
    iccoa_cluster_shm_config_t cfg = make_isolated_cfg("t2", p_state, p_clst, p_nocl, p_dis, p_capp, p_cper, p_ctmp);

    uint8_t *mem = (uint8_t *)calloc(1, CLUSTER_SHM_V2_SIZE);
    CHECK(mem != NULL);
    cluster_h264_shm_t *shm = (cluster_h264_shm_t *)mem;
    cluster_h264_shm_ext_t *ext = (cluster_h264_shm_ext_t *)(mem + CLUSTER_SHM_BASE_SIZE);

    iccoa_cluster_shm_t *cl = iccoa_cluster_shm_create(&cfg);
    CHECK(iccoa_cluster_shm_attach_mem(cl, mem, CLUSTER_SHM_V2_SIZE, 55555u) == ICCOA_OK);

    /* Case 2a: Native cl_probe.so (CarPlay) already owns SHM (reserved[0..1]=0, flags=hb|EXT_V2|ACTIVE) */
    shm->magic       = CLUSTER_SHM_MAGIC;
    shm->total_bytes = 12345u;
    shm->write_pos   = 12345u;
    shm->flags       = (99u << 8) | CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    ext->ext_magic   = CLUSTER_SHM_EXT_MAGIC;
    ext->write_begin = 12345u;
    ext->reserved[0] = 0u;
    ext->reserved[1] = 0u;

    CHECK(iccoa_cluster_shm_activate(cl, 1000u, false) == false);
    CHECK(!iccoa_cluster_shm_is_active(cl));
    /* Must NOT have modified a single bit of cl_probe.so's SHM! */
    CHECK(shm->total_bytes == 12345u);
    CHECK(shm->flags == ((99u << 8) | CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE));
    CHECK(ext->reserved[0] == 0u && ext->reserved[1] == 0u);

    /* CarPlay releases SHM */
    shm->flags &= ~CLUSTER_SHM_FLAG_ACTIVE;

    /* Case 2b: Fresh /tmp/cl_status with rx=1 blocks activation */
    write_file_text(p_clst, "t=500 ev=rx info=1 ctl=1 s111=1 rx=1 frames=120 idr=3\n");
    CHECK(iccoa_cluster_check_cl_status_rx(p_clst) == true);
    CHECK(iccoa_cluster_shm_activate(cl, 2000u, false) == false);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    /* Stale /tmp/cl_status (>6s old) allows activation */
    set_file_age_sec(p_clst, 12);
    CHECK(iccoa_cluster_check_cl_status_rx(p_clst) == false);
    CHECK(iccoa_cluster_shm_activate(cl, 3000u, false) == true);
    CHECK(iccoa_cluster_shm_is_active(cl));
    CHECK(ext->reserved[1] == 55555u);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u);

    /* Case 2c: While ICCOA is active, cl_probe.so takes over SHM (sets reserved[0..1]=0, flags=ACTIVE).
     * ICCOA release() MUST write source=none to state file and MUST NOT clear cl_probe.so's ACTIVE bit! */
    shm->flags       = (150u << 8) | CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    ext->reserved[0] = 0u;
    ext->reserved[1] = 0u;

    iccoa_cluster_shm_release(cl);
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u); /* CarPlay ACTIVE preserved! */
    CHECK((shm->flags >> 8) == 150u);

    char sbuf[512];
    CHECK(read_file_text(p_state, sbuf, sizeof(sbuf)) > 0u);
    CHECK(strstr(sbuf, "source=none\n") != NULL);
    CHECK(strstr(sbuf, "active=0\n") != NULL);

    /* Case 2d: When SHM IS owned by self_pid, release() DOES clear ACTIVE bit */
    shm->flags &= ~CLUSTER_SHM_FLAG_ACTIVE;
    CHECK(iccoa_cluster_shm_activate(cl, 4000u, false) == true);
    CHECK(ext->reserved[1] == 55555u);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u);
    iccoa_cluster_shm_release(cl);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);

    iccoa_cluster_shm_destroy(cl);
    free(mem);
    remove(p_state);
    remove(p_clst);
    printf("  [PASS] CarPlay anti-steal guard & strict PID-owned release verified!\n");
}

/* ============================================================================
 * Test 3: L2 Reconnecting 6s Grace & /tmp/iccoa_no_cluster Real-Time Switch
 * ============================================================================ */

static void test_l2_reconnect_grace_and_switches(void) {
    printf("[TEST 3] L2 reconnecting=1 6s grace, CarPlay abort & /tmp/iccoa_no_cluster switch...\n");

    char p_state[128], p_clst[128], p_nocl[128], p_dis[128], p_capp[128], p_cper[128], p_ctmp[128];
    iccoa_cluster_shm_config_t cfg = make_isolated_cfg("t3", p_state, p_clst, p_nocl, p_dis, p_capp, p_cper, p_ctmp);

    uint8_t *mem = (uint8_t *)calloc(1, CLUSTER_SHM_V2_SIZE);
    CHECK(mem != NULL);
    cluster_h264_shm_t *shm = (cluster_h264_shm_t *)mem;

    iccoa_cluster_shm_t *cl = iccoa_cluster_shm_create(&cfg);
    CHECK(iccoa_cluster_shm_attach_mem(cl, mem, CLUSTER_SHM_V2_SIZE, 61000u) == ICCOA_OK);

    /* 3a: Begin 6s reconnect grace -> ACTIVE stays 1, reconnecting=1, 1Hz heartbeat ticks */
    CHECK(iccoa_cluster_shm_activate(cl, 10000u, false) == true);
    iccoa_cluster_shm_begin_reconnect(cl, 11000u, ICCOA_CLUSTER_RECONNECT_GRACE_MS);
    CHECK(iccoa_cluster_shm_is_active(cl));
    CHECK(iccoa_cluster_shm_is_reconnecting(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u);

    char sbuf[512];
    CHECK(read_file_text(p_state, sbuf, sizeof(sbuf)) > 0u);
    CHECK(strstr(sbuf, "active=1\n") != NULL);
    CHECK(strstr(sbuf, "reconnecting=1\n") != NULL);

    uint32_t hb0 = shm->flags >> 8;
    iccoa_cluster_shm_tick(cl, 12500u, false); /* +1.5s: still within 6s grace */
    CHECK(iccoa_cluster_shm_is_reconnecting(cl));
    CHECK((shm->flags >> 8) > hb0);
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 1u);

    /* Timeout at 11000 + 6000 = 17000ms -> auto clears SHM & state! */
    iccoa_cluster_shm_tick(cl, 17100u, false);
    CHECK(!iccoa_cluster_shm_is_reconnecting(cl));
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);
    CHECK(read_file_text(p_state, sbuf, sizeof(sbuf)) > 0u);
    CHECK(strstr(sbuf, "source=none\n") != NULL && strstr(sbuf, "active=0\n") != NULL);

    /* 3b: CarPlay activates DURING reconnect grace -> IMMEDIATELY aborts grace and yields! */
    CHECK(iccoa_cluster_shm_activate(cl, 20000u, false) == true);
    iccoa_cluster_shm_begin_reconnect(cl, 21000u, ICCOA_CLUSTER_RECONNECT_GRACE_MS);
    CHECK(iccoa_cluster_shm_is_reconnecting(cl));
    iccoa_cluster_shm_tick(cl, 22000u, true /* carplay_active */);
    CHECK(!iccoa_cluster_shm_is_reconnecting(cl));
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);

    /* 3c: /tmp/iccoa_no_cluster disables bypass within 1s tick, removing it re-enables */
    CHECK(iccoa_cluster_shm_activate(cl, 30000u, false) == true);
    CHECK(iccoa_cluster_shm_is_active(cl));
    write_file_text(p_nocl, "1\n");
    iccoa_cluster_shm_tick(cl, 31000u, false);
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);
    remove(p_nocl);
    CHECK(iccoa_cluster_shm_activate(cl, 32000u, false) == true);
    CHECK(iccoa_cluster_shm_is_active(cl));

    /* 3d: cluster_map.conf keep_video_in_bg=0 & enabled=0 override priority */
    write_file_text(p_capp, "enabled=1\nkeep_video_in_bg=1\n");
    write_file_text(p_ctmp, "keep_video_in_bg=0\n");
    iccoa_cluster_shm_tick(cl, 33100u, false);
    CHECK(iccoa_cluster_shm_is_active(cl));
    CHECK(iccoa_cluster_shm_keep_video_in_bg_active(cl) == false);

    write_file_text(p_ctmp, "enabled=0\n");
    iccoa_cluster_shm_tick(cl, 34200u, false);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    iccoa_cluster_shm_destroy(cl);
    free(mem);
    remove(p_state); remove(p_nocl); remove(p_capp); remove(p_ctmp);
    printf("  [PASS] L2 6s reconnect grace, CarPlay abort & runtime kill-switches verified!\n");
}

/* ============================================================================
 * Test 4: Multi-Brand Domestic ICCOA Phones (VID Whitelist, 30s Cache, PB #11, Detect)
 * ============================================================================ */

static void test_multi_brand_detection_and_usb_vids(void) {
    printf("[TEST 4] Multi-brand VID whitelist, 30s last_probed_vid cache & iccoa_brand_detect...\n");

    /* 4a. Expanded USB VID whitelist (never Apple 0x05AC!) */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_SAMSUNG)   == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_XIAOMI)    == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_OPPO)      == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_ONEPLUS)   == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_REALME)    == true); /* 0x2AE5 */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_VIVO)      == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR)     == true); /* 0x29A9 */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR_NEW) == true); /* 0x351D */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_MEIZU)     == true);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_ZTE)         == true); /* 0x19D2 */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_LENOVO)      == true); /* 0x17EF */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_APPLE)       == false);
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HUAWEI)      == false); /* 0x12D1 HiCar */
    CHECK(iccoa_usb_is_supported_phone_vid(ICCOA_USB_VID_HONOR_HICAR) == false); /* 0x339B HiCar */
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_APPLE)      == true);
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HUAWEI)     == true);
    CHECK(iccoa_usb_is_strictly_ignored_vid(ICCOA_USB_VID_HONOR_HICAR)== true);

    /* 4b. Pre-AOA last_probed_vid 30s TTL cache */
    iccoa_usb_aoa_t *usb = iccoa_usb_aoa_create(NULL);
    CHECK(usb != NULL);
    iccoa_usb_aoa_record_probed_vid(usb, 0x2717u, 5000u);
    CHECK(iccoa_usb_aoa_get_last_probed_vid(usb, 5000u)  == 0x2717u);
    CHECK(iccoa_usb_aoa_get_last_probed_vid(usb, 35000u) == 0x2717u);
    CHECK(iccoa_usb_aoa_get_last_probed_vid(usb, 35001u) == 0u); /* expired past 30s */
    /* Apple / Google AOA / Huawei HiCar / Honor HiCar VIDs must not overwrite cached phone VID */
    iccoa_usb_aoa_record_probed_vid(usb, 0x22D9u, 40000u);
    iccoa_usb_aoa_record_probed_vid(usb, 0x18D1u, 41000u);
    iccoa_usb_aoa_record_probed_vid(usb, 0x05ACu, 41500u);
    iccoa_usb_aoa_record_probed_vid(usb, 0x12D1u, 41600u);
    iccoa_usb_aoa_record_probed_vid(usb, 0x339Bu, 41700u);
    CHECK(iccoa_usb_aoa_get_last_probed_vid(usb, 42000u) == 0x22D9u);
    iccoa_usb_aoa_destroy(usb);

    /* 4c. Deterministic brand detection (model + product_name + VID fallback) */
    CHECK(iccoa_brand_detect("SM-S9480", "m3qzhx", 0x04E8u) == ICCOA_BRAND_SAMSUNG);
    CHECK(iccoa_brand_detect("23116PN5BC", "houji", 0u)     == ICCOA_BRAND_XIAOMI);
    CHECK(iccoa_brand_detect("Redmi K70 Pro", "", 0u)       == ICCOA_BRAND_XIAOMI);
    CHECK(iccoa_brand_detect("PGZ110", "OP5A39L1", 0u)      == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("PDEM10", "", 0u)              == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("RMX3888", "", 0u)             == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("V2309A", "PD2309", 0u)        == ICCOA_BRAND_VIVO);
    CHECK(iccoa_brand_detect("PD2307", "", 0u)              == ICCOA_BRAND_VIVO);
    CHECK(iccoa_brand_detect("BVL-AN16", "BVL", 0u)         == ICCOA_BRAND_HONOR);
    CHECK(iccoa_brand_detect("M481Q", "meizu21", 0u)        == ICCOA_BRAND_MEIZU);
    /* Product-name fallback when model is generic */
    CHECK(iccoa_brand_detect("Unknown", "xiaomi_shennong", 0u) == ICCOA_BRAND_XIAOMI);
    /* VID fallback when both model & product_name are empty */
    CHECK(iccoa_brand_detect("", "", 0x04E8u) == ICCOA_BRAND_SAMSUNG);
    CHECK(iccoa_brand_detect("", "", 0x2717u) == ICCOA_BRAND_XIAOMI);
    CHECK(iccoa_brand_detect("", "", 0x22D9u) == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("", "", 0x2A70u) == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("", "", 0x2AE5u) == ICCOA_BRAND_OPPO);
    CHECK(iccoa_brand_detect("", "", 0x2D95u) == ICCOA_BRAND_VIVO);
    CHECK(iccoa_brand_detect("", "", 0x351Du) == ICCOA_BRAND_HONOR);
    CHECK(iccoa_brand_detect("", "", 0x2A45u) == ICCOA_BRAND_MEIZU);
    CHECK(iccoa_brand_detect("", "", 0x19D2u) == ICCOA_BRAND_GENERIC);

    CHECK(strcmp(iccoa_brand_name(0), "generic") == 0);
    CHECK(strcmp(iccoa_brand_name(1), "samsung") == 0);
    CHECK(strcmp(iccoa_brand_name(2), "xiaomi")  == 0);
    CHECK(strcmp(iccoa_brand_name(3), "oppo")    == 0);
    CHECK(strcmp(iccoa_brand_name(4), "vivo")    == 0);
    CHECK(strcmp(iccoa_brand_name(5), "honor")   == 0);
    CHECK(strcmp(iccoa_brand_name(6), "meizu")   == 0);

    /* 4d. AuthRequest.product_name (PB #11) saved into iccoa_auth_session_t.peer_product_name */
    iccoa_pb_auth_request_t req_in, req_out;
    memset(&req_in, 0, sizeof(req_in));
    req_in.version = ICCOA_PROTO_VER_1_7;
    snprintf(req_in.model, sizeof(req_in.model), "SM-S9480");
    snprintf(req_in.product_name, sizeof(req_in.product_name), "e3qzcx");
    req_in.has_product_name = true;
    uint8_t pb[512];
    size_t pb_len = 0u;
    CHECK(iccoa_pb_encode_auth_request(&req_in, pb, sizeof(pb), &pb_len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_auth_request(pb, pb_len, &req_out) == ICCOA_OK);
    CHECK(req_out.has_product_name);
    CHECK(strcmp(req_out.product_name, "e3qzcx") == 0);

    printf("  [PASS] Multi-brand VIDs, 30s cache, PB #11 product_name & iccoa_brand_detect verified!\n");
}

/* ============================================================================
 * Test 5: Wireless CarPlay Detection (/tmp/cl_status + fresh/stale cluster_cp.state)
 * ============================================================================ */

static void test_vehicle_wireless_carplay_guard(void) {
    printf("[TEST 5] iccoa_vehicle wireless CarPlay (/tmp/cl_status + fresh/stale cluster_cp.state)...\n");

    ensure_build_dir();
    const char *br_path  = "build/test_v17_br.state";
    const char *hud_path = "build/test_v17_hud.state";
    const char *cls_path = "build/test_v17_cl_status";
    remove(br_path); remove(hud_path); remove(cls_path);

    iccoa_vehicle_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.bridge_state_path = br_path;
    vcfg.hud_state_path    = hud_path;
    vcfg.cl_status_path    = cls_path;
    iccoa_vehicle_t *veh = iccoa_vehicle_create(&vcfg);
    CHECK(veh != NULL);

    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* 5a: Fresh /tmp/cl_status with rx=1 -> detects wired+wireless CarPlay immediately! */
    write_file_text(cls_path, "t=1024 ev=rx info=1 ctl=1 s111=1 rx=1 frames=50 idr=2\n");
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);

    /* rx=0 -> clears */
    write_file_text(cls_path, "t=1030 ev=rx_ended rx=0 frames=50\n");
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Stale rx=1 (>6s) -> ignored */
    write_file_text(cls_path, "t=1024 ev=rx rx=1 frames=50\n");
    set_file_age_sec(cls_path, 15);
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);
    remove(cls_path);

    /* 5b: Fresh foreign /tmp/cluster_cp.state -> detects CarPlay! */
    write_file_text(hud_path,
                    "@cluster_cp\nsession_active:b:true\nroute_state:n:1\nsource_name:s:Apple Maps\n");
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == true);

    /* Stale foreign /tmp/cluster_cp.state (>15s) -> does NOT lock out main projection! */
    set_file_age_sec(hud_path, 45);
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Fresh ICCOA-owned /tmp/cluster_cp.state -> NEVER self-triggers CarPlay! */
    write_file_text(hud_path,
                    "@cluster_cp\nsession_active:b:true\nroute_state:n:1\nsource_name:s:ICCOA CarLink\n");
    iccoa_vehicle_invalidate_bridge_cache(veh);
    CHECK(iccoa_vehicle_is_carplay_active(veh) == false);

    /* Sticky carPlayYield=true in VWTouaregPlus JSON -> MUST STILL remain ignored! */
    const char *sticky =
        "{\"effectiveNight\":false,\"vehicle\":{\"gear\":\"D\",\"speedKmh\":30.0},"
        "\"btMedia\":{\"carPlayYield\":true},\"audioFocus\":{\"activeConn\":162,\"activeEntConn\":162}}";
    iccoa_vehicle_status_t st;
    CHECK(iccoa_vehicle_apply_status_json(veh, sticky, &st) == 0);
    CHECK(st.carplay_active == 0);

    iccoa_vehicle_destroy(veh);
    remove(br_path); remove(hud_path); remove(cls_path);
    printf("  [PASS] Wireless CarPlay (/tmp/cl_status + fresh cluster_cp.state + no sticky yield) verified!\n");
}

/* ============================================================================
 * Test 6: Session Integration — keep_video_in_bg=1 & /tmp/iccoa_idr_req Polling
 * ============================================================================ */

typedef struct {
    uint8_t  rx_buf[4096];
    size_t   rx_len;
    size_t   rx_pos;
    uint8_t  tx_buf[16384];
    size_t   tx_len;
    uint32_t tx_writes;
    bool     connected;
} mock_pipe_t;

static int mp_read(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_pipe_t *p = (mock_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_IO;
    if (p->rx_pos >= p->rx_len) return 0;
    size_t n = ICCOA_MIN(max_len, p->rx_len - p->rx_pos);
    memcpy(buf, p->rx_buf + p->rx_pos, n);
    p->rx_pos += n;
    return (int)n;
}

static int mp_write(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_pipe_t *p = (mock_pipe_t *)impl;
    if (!p->connected) return ICCOA_ERR_IO;
    if (p->tx_len + len <= sizeof(p->tx_buf)) {
        memcpy(p->tx_buf + p->tx_len, data, len);
        p->tx_len += len;
    }
    p->tx_writes++;
    return ICCOA_OK;
}

static bool mp_is_conn(void *impl) {
    return ((mock_pipe_t *)impl)->connected;
}

static const iccoa_transport_ops_t g_mp_ops = {
    .read_bulk     = mp_read,
    .write_bulk    = mp_write,
    .reset_device  = NULL,
    .is_connected  = mp_is_conn,
    .close_session = NULL
};

static void mp_push_mux_frame(mock_pipe_t *p, uint32_t ch, const uint8_t *payload, size_t len) {
    size_t wire_body = (len < 8u) ? 8u : len;
    CHECK(p->rx_len + 8u + wire_body <= sizeof(p->rx_buf));
    iccoa_wr_be32(p->rx_buf + p->rx_len + 0u, ch);
    iccoa_wr_be32(p->rx_buf + p->rx_len + 4u, (uint32_t)len);
    memcpy(p->rx_buf + p->rx_len + 8u, payload, len);
    if (wire_body > len) {
        memset(p->rx_buf + p->rx_len + 8u + len, 0, wire_body - len);
    }
    p->rx_len += 8u + wire_body;
}

static bool buf_contains_ascii(const uint8_t *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || len < nlen) return false;
    for (size_t i = 0u; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) return true;
    }
    return false;
}

static void test_session_keep_bg_and_idr_req(void) {
    printf("[TEST 6] Session keep_video_in_bg=1 suppression & /tmp/iccoa_idr_req M13 IDR...\n");

    char p_state[128], p_clst[128], p_nocl[128], p_dis[128], p_capp[128], p_cper[128], p_ctmp[128];
    iccoa_cluster_shm_config_t cl_cfg = make_isolated_cfg("t6", p_state, p_clst, p_nocl, p_dis, p_capp, p_cper, p_ctmp);
    const char *idr_path = "build/test_cl_t6_idr_req";
    remove(idr_path);

    uint8_t *mem = (uint8_t *)calloc(1, CLUSTER_SHM_V2_SIZE);
    CHECK(mem != NULL);
    iccoa_cluster_shm_t *cl = iccoa_cluster_shm_create(&cl_cfg);
    CHECK(iccoa_cluster_shm_attach_mem(cl, mem, CLUSTER_SHM_V2_SIZE, 77777u) == ICCOA_OK);

    iccoa_crypto_ctx_t crypto;
    CHECK(iccoa_crypto_init(&crypto, NULL) == ICCOA_OK);
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    CHECK(iccoa_crypto_load_or_create_identity(&crypto, &cfg) == ICCOA_OK);

    mock_pipe_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.connected = true;
    iccoa_transport_t tr = { &g_mp_ops, &mp };

    iccoa_session_options_t sopts;
    memset(&sopts, 0, sizeof(sopts));
    sopts.cfg                   = &cfg;
    sopts.crypto                = &crypto;
    sopts.cluster_shm           = cl;
    sopts.probed_vid            = 0x04E8u;
    sopts.idr_req_path          = idr_path;
    sopts.disable_bridge_flags  = true;
    sopts.view_hide_debounce_ms = 0u; /* immediate for deterministic test */

    iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
    CHECK(sess != NULL);

    /* Drive real RTSP M1/M5/M6/M7 -> PLAYING so cluster_shm_attach & /tmp/iccoa_idr_req send real M13 IDR! */
    iccoa_mux_t *mux = iccoa_session_get_mux(sess);
    CHECK(iccoa_mux_bind_channel(mux, ICCOA_PORT_RTSP, 5u, ICCOA_MUX_MSG_TYPE_RAW) == ICCOA_OK);

    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    const char *m5 = "SET_PARAMETER rtsp://127.0.0.1/wfd1.0 RTSP/1.0\r\nCSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: 27\r\n\r\nwfd_trigger_method: SETUP\r\n";
    const char *m6_ok = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: SESS17\r\n\r\n";
    const char *m7_ok = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: SESS17\r\n\r\n";

    mp_push_mux_frame(&mp, 5u, (const uint8_t *)m1, strlen(m1));
    mp_push_mux_frame(&mp, 5u, (const uint8_t *)m5, strlen(m5));
    mp_push_mux_frame(&mp, 5u, (const uint8_t *)m6_ok, strlen(m6_ok));
    mp_push_mux_frame(&mp, 5u, (const uint8_t *)m7_ok, strlen(m7_ok));
    for (int i = 0; i < 4; i++) {
        CHECK(iccoa_session_poll_once(sess, 0u) == 1);
    }

    iccoa_session_stats_t sst;
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.rtsp_playing == true);
    /* Activating cluster_shm on M7 PLAY 200 OK automatically fires cluster_shm_attach M13 IDR! */
    CHECK(iccoa_cluster_shm_is_active(cl) == true);
    CHECK(iccoa_cluster_shm_keep_video_in_bg_active(cl) == true);
    CHECK(sst.idr_reqs_tx >= 1u);
    CHECK(buf_contains_ascii(mp.tx_buf, mp.tx_len, "wfd_idr_request\r\n"));

    /* Now trigger /tmp/iccoa_idr_req change after >=1000ms IDR throttle -> must fire M13 IDR! */
    uint64_t idr_before = sst.idr_reqs_tx;
    mp.tx_len = 0u;
    write_file_text(idr_path, "1\n");
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 1500u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.cluster_idr_reqs == 1u);
    CHECK(sst.idr_reqs_tx == idr_before + 1u);
    CHECK(buf_contains_ascii(mp.tx_buf, mp.tx_len, "wfd_idr_request\r\n"));

    /* Second change in /tmp/iccoa_idr_req (same second, new counter value "2\n") -> fires again! */
    mp.tx_len = 0u;
    write_file_text(idr_path, "2\n");
    CHECK(iccoa_session_tick(sess, iccoa_monotonic_ms() + 3000u) == ICCOA_OK);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.cluster_idr_reqs == 2u);
    CHECK(sst.idr_reqs_tx == idr_before + 2u);
    CHECK(buf_contains_ascii(mp.tx_buf, mp.tx_len, "wfd_idr_request\r\n"));

    /* Simulate reverse gear (veh_occluded=1) -> foreground drops, NotifyCarToBackground SUPPRESSED! */
    iccoa_vehicle_status_t vst;
    memset(&vst, 0, sizeof(vst));
    vst.valid = 1;
    vst.effective_night = 0;
    vst.reverse_gear = 1;
    vst.active_conn = 167;
    vst.active_ent_conn = 167;
    iccoa_session_on_vehicle_status(sess, &vst);

    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.foreground == false);
    CHECK(sst.veh_occluded == true);
    CHECK(sst.fg_bg_tx == 0u);
    CHECK(sst.bg_suppressed_for_cluster == 1u);

    /* Return from reverse gear -> foreground true */
    vst.reverse_gear = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    iccoa_session_get_stats(sess, &sst);
    CHECK(sst.foreground == true);

    /* :6030/status veh_power_off MUST immediately release SHM & block re-activation across ticks */
    cluster_h264_shm_t *shm = (cluster_h264_shm_t *)mem;
    vst.power_off = 1;
    iccoa_session_on_vehicle_status(sess, &vst);
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);
    uint32_t hb_poff = shm->flags >> 8;
    uint64_t t_poff = iccoa_monotonic_ms() + 5000u;
    CHECK(iccoa_session_tick(sess, t_poff) == ICCOA_OK);
    CHECK(iccoa_session_tick(sess, t_poff + 1500u) == ICCOA_OK);
    CHECK(!iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) == 0u);
    CHECK((shm->flags >> 8) == hb_poff);

    /* Clearing :6030/status veh_power_off immediately allows cluster SHM re-activation */
    vst.power_off = 0;
    iccoa_session_on_vehicle_status(sess, &vst);
    CHECK(iccoa_session_tick(sess, t_poff + 1600u) == ICCOA_OK);
    CHECK(iccoa_cluster_shm_is_active(cl));
    CHECK((shm->flags & CLUSTER_SHM_FLAG_ACTIVE) != 0u);

    /* Power off via bridge callback MUST also release cluster SHM immediately */
    iccoa_session_on_power(sess, true, 1, 0);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    /* Re-enable cluster SHM after power on, then disconnect MUST release cleanly */
    iccoa_session_on_power(sess, false, 0, 1);
    CHECK(iccoa_cluster_shm_activate(cl, t_poff + 3000u, false) == true);
    iccoa_session_disconnect(sess);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    iccoa_session_destroy(sess);
    iccoa_crypto_free(&crypto);
    iccoa_cluster_shm_destroy(cl);
    free(mem);
    remove(p_state);
    remove(idr_path);
    printf("  [PASS] Session keep_video_in_bg=1, veh_power_off SHM release & /tmp/iccoa_idr_req M13 IDR verified!\n");
}

/* ============================================================================
 * Test 7: Activate Retry Backoff (>=1000ms) — Zero 200Hz I/O Storm & No Counter Inflation
 * ============================================================================ */

static void test_activate_retry_throttle_no_io_storm(void) {
    printf("[7] Testing >=1000ms activate retry throttle (zero 200Hz I/O storm & carplay_blocks stability)...\n");

    void *mem = calloc(1u, CLUSTER_SHM_V2_SIZE);
    CHECK(mem != NULL);

    ensure_build_dir();
    const char *p_state = "build/test_cl_t7_state.txt";
    const char *p_clst  = "build/test_cl_t7_clst.txt";
    const char *p_nocl  = "build/test_cl_t7_nocl.txt";
    const char *p_dis   = "build/test_cl_t7_dis.txt";
    const char *p_capp  = "build/test_cl_t7_capp.conf";
    const char *p_cper  = "build/test_cl_t7_cper.conf";
    const char *p_ctmp  = "build/test_cl_t7_ctmp.conf";
    remove(p_state); remove(p_clst); remove(p_nocl); remove(p_dis);
    remove(p_capp); remove(p_cper); remove(p_ctmp);

    write_file_text(p_nocl, "1\n");

    iccoa_cluster_shm_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.state_path           = p_state;
    cfg.cl_status_path       = p_clst;
    cfg.no_cluster_path      = p_nocl;
    cfg.disable_file_path    = p_dis;
    cfg.conf_app_path        = p_capp;
    cfg.conf_persist_path    = p_cper;
    cfg.conf_tmp_path        = p_ctmp;
    cfg.disable_castd_notify = true;

    iccoa_cluster_shm_t *cl = iccoa_cluster_shm_create(&cfg);
    CHECK(cl != NULL);
    CHECK(iccoa_cluster_shm_attach_mem(cl, mem, CLUSTER_SHM_V2_SIZE, 77777u) == ICCOA_OK);

    /* Case A: /tmp/iccoa_no_cluster active -> 200 calls at 5ms cadence (10000..10995ms)
     * must trigger AT MOST 1 config reload (zero 200Hz fopen/stat storm!) */
    iccoa_cluster_shm_stats_t st0, st1;
    iccoa_cluster_shm_get_stats(cl, &st0);
    for (uint64_t t = 10000u; t < 11000u; t += 5u) {
        iccoa_cluster_shm_tick(cl, t, false);
        CHECK(iccoa_cluster_shm_activate(cl, t, false) == false);
    }
    iccoa_cluster_shm_get_stats(cl, &st1);
    CHECK(st1.config_reloads == st0.config_reloads + 1u);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    /* Remove switch -> after >=1000ms (t=11005ms), activation succeeds cleanly */
    remove(p_nocl);
    CHECK(iccoa_cluster_shm_activate(cl, 11005u, false) == true);
    CHECK(iccoa_cluster_shm_is_active(cl));
    iccoa_cluster_shm_release(cl);

    /* Case B: CarPlay occupies SHM -> 200 calls at 5ms cadence (20000..20995ms)
     * must NOT inflate carplay_blocks beyond 1 and must NOT reload config repeatedly */
    cluster_h264_shm_t     *shm = (cluster_h264_shm_t *)mem;
    cluster_h264_shm_ext_t *ext = (cluster_h264_shm_ext_t *)((uint8_t *)mem + CLUSTER_SHM_BASE_SIZE);
    shm->magic       = CLUSTER_SHM_MAGIC;
    shm->flags       = (55u << 8) | CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    ext->ext_magic   = CLUSTER_SHM_EXT_MAGIC;
    ext->reserved[0] = 0u;
    ext->reserved[1] = 0u;

    iccoa_cluster_shm_get_stats(cl, &st0);
    for (uint64_t t = 20000u; t < 21000u; t += 5u) {
        iccoa_cluster_shm_tick(cl, t, false);
        CHECK(iccoa_cluster_shm_activate(cl, t, false) == false);
    }
    iccoa_cluster_shm_get_stats(cl, &st1);
    CHECK(st1.carplay_blocks == st0.carplay_blocks + 1u);
    CHECK(st1.config_reloads == st0.config_reloads + 1u);
    CHECK(!iccoa_cluster_shm_is_active(cl));

    /* Clear CarPlay SHM -> after >=1000ms (t=21005ms), activation succeeds cleanly */
    shm->flags &= ~CLUSTER_SHM_FLAG_ACTIVE;
    CHECK(iccoa_cluster_shm_activate(cl, 21005u, false) == true);
    CHECK(iccoa_cluster_shm_is_active(cl));

    iccoa_cluster_shm_destroy(cl);
    free(mem);
    remove(p_state); remove(p_clst); remove(p_nocl); remove(p_dis);
    remove(p_capp); remove(p_cper); remove(p_ctmp);
    printf("  [PASS] >=1000ms retry backoff (config_reloads=1, carplay_blocks=1 across 200x 5ms ticks) verified!\n");
}

int main(void) {
    printf("=== touareg-iccoa v1.7 Cluster SHM V2 & Multi-Brand Test Suite ===\n");
    test_shm_v2_ring_wrap_sps_pps_and_au_tail();
    test_carplay_guard_and_pid_safe_release();
    test_l2_reconnect_grace_and_switches();
    test_multi_brand_detection_and_usb_vids();
    test_vehicle_wireless_carplay_guard();
    test_session_keep_bg_and_idr_req();
    test_activate_retry_throttle_no_io_storm();
    printf("\nALL CLUSTER SHM V2 TESTS PASSED (%d checks)!\n", g_checks);
    return 0;
}
