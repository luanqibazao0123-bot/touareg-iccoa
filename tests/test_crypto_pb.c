/**
 * @file test_crypto_pb.c
 * @brief Comprehensive host unit tests for touareg-iccoa Wave 1 core:
 *        CRC-16/ARC, UCar 20B header & SEND_SYNC ACK, Protobuf3 codec (all 22 ICCOA
 *        messages + unknown field skipping + bounds checks), P-256 first pairing &
 *        quick reconnect handshake, persistence reload, AES-128-GCM multi-segment /
 *        tamper rejection / 0-byte passthrough, and Python cryptography cross-check CLI.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <direct.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"
#include "iccoa_crypto.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        g_fail++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_fail; \
    fn(); \
    if (g_fail == _before) { \
        g_pass++; \
        printf("  [PASS] %s\n", #fn); \
    } else { \
        printf("  [FAIL] %s\n", #fn); \
    } \
} while (0)

/* ============================================================================
 * 1. CRC-16/ARC & UCar 20B Header + ACK Tests
 * ============================================================================ */

static void test_crc16_arc_vectors(void) {
    /* Standard CRC-16/ARC ("123456789") == 0xBB3D (NOT MODBUS 0x4B37!) */
    const uint8_t std_vec[] = "123456789";
    uint16_t crc = iccoa_crc16_arc(std_vec, 9);
    CHECK(crc == 0xBB3Du);
    CHECK(iccoa_crc16_arc(NULL, 0) == 0x0000u);
    const uint8_t single[1] = { 0x01 };
    CHECK(iccoa_crc16_arc(single, 1) == 0xC0C1u);
}

static void test_ucar_header_and_ack(void) {
    /* Verify audited enum values */
    CHECK(ICCOA_FMT_RAW == 0);
    CHECK(ICCOA_FMT_PB3 == 1);
    CHECK(ICCOA_CAT_ACK == 7);
    CHECK(ICCOA_MSG_SEND == 0);
    CHECK(ICCOA_MSG_REQ == 1);
    CHECK(ICCOA_MSG_RES == 2);
    CHECK(ICCOA_MSG_SEND_SYNC == 3);

    iccoa_ucar_header_t h;
    memset(&h, 0, sizeof(h));
    h.total_len   = 20u + 42u;
    h.seq         = 0x12345678u;
    h.timestamp   = 1730000000u;
    h.source      = ICCOA_SRC_PHONE;     /* 1 */
    h.data_format = ICCOA_FMT_PB3;       /* 1 -> <<1 = 2 */
    h.msg_type    = ICCOA_MSG_SEND_SYNC; /* 3 -> <<3 = 24 */
    h.category    = ICCOA_CAT_CONTROL;   /* 1 */
    h.method      = ICCOA_CTRL_NOTIFY_NAVIGATION_INFO; /* 11 */
    h.reserved    = 0x00A5u;

    uint8_t wire[20];
    CHECK(iccoa_ucar_pack_header(wire, &h) == ICCOA_OK);
    CHECK(iccoa_rd_be32(wire + 0) == 62u);
    CHECK(iccoa_rd_be32(wire + 4) == 0x12345678u);
    CHECK(iccoa_rd_be32(wire + 8) == 1730000000u);
    CHECK(wire[12] == (uint8_t)(1u | (1u << 1) | (3u << 3))); /* 0x1B */
    CHECK(wire[13] == 1u);
    CHECK(iccoa_rd_be16(wire + 14) == 11u);
    CHECK(iccoa_rd_be16(wire + 16) == 0x00A5u);
    CHECK(iccoa_rd_be16(wire + 18) == iccoa_crc16_arc(wire, 18));

    iccoa_ucar_header_t parsed;
    CHECK(iccoa_ucar_unpack_header(wire, &parsed) == ICCOA_OK);
    CHECK(parsed.total_len == 62u);
    CHECK(parsed.seq == 0x12345678u);
    CHECK(parsed.timestamp == 1730000000u);
    CHECK(parsed.source == ICCOA_SRC_PHONE);
    CHECK(parsed.data_format == ICCOA_FMT_PB3);
    CHECK(parsed.msg_type == ICCOA_MSG_SEND_SYNC);
    CHECK(parsed.category == ICCOA_CAT_CONTROL);
    CHECK(parsed.method == 11u);
    CHECK(parsed.reserved == 0x00A5u);
    CHECK(iccoa_ucar_needs_ack(&parsed));

    /* Corrupt 1 bit -> CRC mismatch */
    wire[5] ^= 0x01u;
    CHECK(iccoa_ucar_unpack_header(wire, &parsed) == ICCOA_ERR_CRC);
    wire[5] ^= 0x01u;

    /* Invalid length < 20 even with valid CRC -> PROTO error */
    iccoa_wr_be32(wire, 19u);
    iccoa_wr_be16(wire + 18, iccoa_crc16_arc(wire, 18));
    CHECK(iccoa_ucar_unpack_header(wire, &parsed) == ICCOA_ERR_PROTO);

    /* Mandatory ACK for SEND_SYNC(3) */
    uint8_t ack_wire[20];
    CHECK(iccoa_build_ack_header(ack_wire, 0x12345678u, 1730000001u) == ICCOA_OK);
    iccoa_ucar_header_t ack;
    CHECK(iccoa_ucar_unpack_header(ack_wire, &ack) == ICCOA_OK);
    CHECK(ack.total_len == 20u);
    CHECK(ack.seq == 0x12345678u);
    CHECK(ack.timestamp == 1730000001u);
    CHECK(ack.source == ICCOA_SRC_CAR);
    CHECK(ack.data_format == ICCOA_FMT_RAW);   /* 0 */
    CHECK(ack.msg_type == ICCOA_MSG_RES);      /* 2 */
    CHECK(ack.category == ICCOA_CAT_ACK);      /* 7 */
    CHECK(ack.method == 0u);
    CHECK(ack.reserved == 0u);
    CHECK(ack_wire[12] == (uint8_t)(0u | (0u << 1) | (2u << 3))); /* 0x10 */
    CHECK(!iccoa_ucar_needs_ack(&ack));
}

static void test_config_pin_and_aoa_serial(void) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    CHECK(cfg.video_w == 1664u);
    CHECK(cfg.video_h == 736u);
    CHECK(cfg.dpi == 240u);
    CHECK(cfg.fps == 30u);
    CHECK(cfg.support_hevc == false);
    CHECK(strcmp(cfg.persist_dir, "/mnt/persist_new/vw_iccoa") == 0);

    const uint8_t cid[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
    iccoa_config_set_car_id(&cfg, cid);
    CHECK(strcmp(cfg.car_id, "010203040506") == 0);
    CHECK(strcmp(cfg.usb_pin, "AQIDBAUG") == 0); /* Base64(010203040506) */

    char sinfo[32];
    CHECK(iccoa_config_format_screen_info(&cfg, sinfo, sizeof(sinfo)) > 0);
    CHECK(strcmp(sinfo, "1664_736_240") == 0);

    char serial[128];
    CHECK(iccoa_config_format_aoa_serial(&cfg, serial, sizeof(serial)) > 0);
    CHECK(strcmp(serial, "010203040506;00010001;VW Touareg;AQIDBAUG;1.5;0000") == 0);

    /* Safe car_id PIN generator: 100% alphanumeric [0-9A-Za-z] (no '+'/'/') */
    CHECK(iccoa_usb_pin_is_alnum("AQIDBAUG") == true);
    CHECK(iccoa_usb_pin_is_alnum("AB+CD/EF") == false);
    {
        iccoa_crypto_ctx_t safe_ctx;
        CHECK(iccoa_crypto_init(&safe_ctx, NULL) == ICCOA_OK);
        for (int k = 0; k < 32; k++) {
            uint8_t gid[6];
            char gpin[9];
            CHECK(iccoa_crypto_generate_safe_car_id(&safe_ctx, gid) == ICCOA_OK);
            iccoa_crypto_calc_usb_pin(gid, gpin);
            CHECK(iccoa_usb_pin_is_alnum(gpin) == true);
        }
        iccoa_crypto_free(&safe_ctx);
    }

    /* CarCertificate PB3 round-trip (cat=6, port=57249) */
    {
        const char *sample = "eyJ2ZXJzaW9uIjoxfQ==";
        iccoa_pb_car_certificate_t in_c = { (const uint8_t *)sample, strlen(sample) };
        uint8_t enc[64];
        size_t enc_len = 0;
        CHECK(iccoa_pb_encode_car_certificate(&in_c, enc, sizeof(enc), &enc_len) == ICCOA_OK);
        iccoa_pb_car_certificate_t out_c;
        CHECK(iccoa_pb_decode_car_certificate(enc, enc_len, &out_c) == ICCOA_OK);
        CHECK(out_c.content_len == strlen(sample));
        CHECK(memcmp(out_c.content, sample, out_c.content_len) == 0);
    }

    /* Test UTF-8 truncation >16B (Chinese chars are 3B each) */
    snprintf(cfg.short_name, sizeof(cfg.short_name), "%s", "\xE5\xA4\xA7\xE4\xBC\x97\xE9\x80\x94\xE9\x94\x90P2878\xE8\xBD\xA6\xE6\x9C\xBA");
    CHECK(iccoa_config_format_aoa_serial(&cfg, serial, sizeof(serial)) > 0);
    /* Extract 3rd field and verify byte length <= 16 and ends with UTF-8 ellipsis E2 80 A6 */
    const char *f1 = strchr(serial, ';'); CHECK(f1 != NULL);
    const char *f2 = strchr(f1 + 1, ';'); CHECK(f2 != NULL);
    const char *f3 = strchr(f2 + 1, ';'); CHECK(f3 != NULL);
    size_t name_len = (size_t)(f3 - (f2 + 1));
    CHECK(name_len <= 16u && name_len >= 3u);
    CHECK((uint8_t)f3[-3] == 0xE2u && (uint8_t)f3[-2] == 0x80u && (uint8_t)f3[-1] == 0xA6u);
}

/* ============================================================================
 * 2. Protobuf3 Wire Codec, All 22 Messages, Unknown Fields & Bounds Checks
 * ============================================================================ */

static void test_pb3_primitives_and_bounds(void) {
    uint8_t buf[128];
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, buf, sizeof(buf));
    CHECK(iccoa_pb_w_int32(&w, 1, -42) == ICCOA_OK);
    CHECK(iccoa_pb_w_uint64(&w, 2, 0xFEDCBA9876543210ULL) == ICCOA_OK);
    CHECK(iccoa_pb_w_double(&w, 3, 39.9042) == ICCOA_OK);
    CHECK(iccoa_pb_w_float(&w, 4, -12.5f) == ICCOA_OK);
    uint8_t sub_raw[16];
    iccoa_pb_writer_t sw;
    iccoa_pb_w_init(&sw, sub_raw, sizeof(sub_raw));
    CHECK(iccoa_pb_w_string(&sw, 1, "nested") == ICCOA_OK);
    CHECK(iccoa_pb_w_submsg(&w, 5, sub_raw, sw.pos) == ICCOA_OK);

    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, buf, w.pos);
    uint32_t fn = 0; uint8_t wt = 0; uint64_t uv = 0;
    double dv = 0.0; float fv = 0.0f;
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK && fn == 1 && wt == ICCOA_PB_WT_VARINT);
    CHECK(iccoa_pb_r_varint(&r, &uv) == ICCOA_OK && (int32_t)uv == -42);
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK && fn == 2 && wt == ICCOA_PB_WT_VARINT);
    CHECK(iccoa_pb_r_varint(&r, &uv) == ICCOA_OK && uv == 0xFEDCBA9876543210ULL);
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK && fn == 3 && wt == ICCOA_PB_WT_FIXED64);
    CHECK(iccoa_pb_r_double(&r, &dv) == ICCOA_OK && fabs(dv - 39.9042) < 1e-12);
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK && fn == 4 && wt == ICCOA_PB_WT_FIXED32);
    CHECK(iccoa_pb_r_float(&r, &fv) == ICCOA_OK && fabsf(fv - (-12.5f)) < 1e-6f);
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK && fn == 5 && wt == ICCOA_PB_WT_LEN);
    iccoa_pb_reader_t sr;
    CHECK(iccoa_pb_r_submsg(&r, &sr) == ICCOA_OK);
    CHECK(iccoa_pb_r_tag(&sr, &fn, &wt) == ICCOA_OK && fn == 1 && wt == ICCOA_PB_WT_LEN);
    char sbuf[16];
    CHECK(iccoa_pb_r_string_copy(&sr, sbuf, sizeof(sbuf)) == ICCOA_OK && strcmp(sbuf, "nested") == 0);
    CHECK(iccoa_pb_r_eof(&sr) && iccoa_pb_r_eof(&r));

    /* Overflow on write */
    uint8_t tiny[2];
    iccoa_pb_w_init(&w, tiny, sizeof(tiny));
    CHECK(iccoa_pb_w_string(&w, 1, "overflow") == ICCOA_ERR_OVERFLOW);

    /* Truncated length-delimited field on read -> ICCOA_ERR_PROTO */
    const uint8_t bad_trunc[] = { 0x0A, 0x10, 0x01, 0x02 }; /* field 1 len=16, only 2B follow */
    iccoa_pb_r_init(&r, bad_trunc, sizeof(bad_trunc));
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_OK);
    const uint8_t *ptr = NULL; size_t slen = 0;
    CHECK(iccoa_pb_r_bytes(&r, &ptr, &slen) == ICCOA_ERR_PROTO);

    /* Field number 0 -> ICCOA_ERR_PROTO */
    const uint8_t bad_fn0[] = { 0x00, 0x01 };
    iccoa_pb_r_init(&r, bad_fn0, sizeof(bad_fn0));
    CHECK(iccoa_pb_r_tag(&r, &fn, &wt) == ICCOA_ERR_PROTO);
}

static void test_pb3_all_messages_and_unknown_skip(void) {
    uint8_t buf[2048];
    size_t len = 0;

    /* 1. AuthRequest */
    iccoa_pb_auth_request_t ar, ar2;
    memset(&ar, 0, sizeof(ar));
    ar.version = ICCOA_PROTO_VER_1_5;
    memset(ar.auth_pk, 0x11, 64); ar.auth_pk_len = 64;
    memset(ar.auth_pk_hmac, 0x22, 32); ar.auth_pk_hmac_len = 32;
    memset(ar.agreement_pk, 0x33, 64); ar.agreement_pk_len = 64;
    memset(ar.agreement_pk_sig, 0x44, 71); ar.agreement_pk_sig_len = 71;
    memset(ar.random, 0x55, 32); ar.random_len = 32;
    memcpy(ar.id, "SM-S9480-ID", 11); ar.id_len = 11;
    snprintf(ar.model, sizeof(ar.model), "SM-S9480");
    ar.user_confirmed = true;
    ar.has_work_modes = true; ar.work_modes = 257;
    ar.has_product_name = true; snprintf(ar.product_name, sizeof(ar.product_name), "Samsung S26 Ultra");
    CHECK(iccoa_pb_encode_auth_request(&ar, buf, sizeof(buf), &len) == ICCOA_OK);
    /* Append unknown fields (varint #99, fixed64 #100, bytes #101, fixed32 #102) */
    iccoa_pb_writer_t uw;
    iccoa_pb_w_init(&uw, buf + len, sizeof(buf) - len);
    CHECK(iccoa_pb_w_uint32(&uw, 99, 12345) == ICCOA_OK);
    CHECK(iccoa_pb_w_double(&uw, 100, 99.5) == ICCOA_OK);
    CHECK(iccoa_pb_w_string(&uw, 101, "future_field_value") == ICCOA_OK);
    CHECK(iccoa_pb_w_float(&uw, 102, 3.14f) == ICCOA_OK);
    len += uw.pos;
    CHECK(iccoa_pb_decode_auth_request(buf, len, &ar2) == ICCOA_OK);
    CHECK(ar2.version == 1281 && ar2.auth_pk_len == 64 && ar2.agreement_pk_sig_len == 71);
    CHECK(ar2.user_confirmed == true && ar2.has_work_modes && ar2.work_modes == 257);
    CHECK(strcmp(ar2.model, "SM-S9480") == 0 && strcmp(ar2.product_name, "Samsung S26 Ultra") == 0);

    /* 2. AuthResponse v1.5 (fields 1..10) */
    iccoa_pb_auth_response_t resp, resp2;
    memset(&resp, 0, sizeof(resp));
    resp.version = ICCOA_PROTO_VER_1_5; /* 1281 */
    memset(resp.auth_pk, 0xAA, 64); resp.auth_pk_len = 64;
    memset(resp.auth_pk_hmac, 0xBB, 32); resp.auth_pk_hmac_len = 32;
    memset(resp.agreement_pk, 0xCC, 64); resp.agreement_pk_len = 64;
    memset(resp.agreement_pk_sig, 0xDD, 70); resp.agreement_pk_sig_len = 70;
    memset(resp.random, 0xEE, 32); resp.random_len = 32;
    resp.result = ICCOA_AUTH_RES_OK;
    resp.has_work_modes = true; resp.work_modes = 1;
    resp.has_day_or_night_mode = true; resp.day_or_night_mode = ICCOA_DAY_NIGHT_NIGHT;
    resp.has_screen_info = true; snprintf(resp.screen_info, sizeof(resp.screen_info), "1664_736_240");
    CHECK(iccoa_pb_encode_auth_response(&resp, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_auth_response(buf, len, &resp2) == ICCOA_OK);
    CHECK(resp2.version == 1281 && resp2.result == 0);
    CHECK(resp2.has_work_modes && resp2.work_modes == 1);
    CHECK(resp2.has_day_or_night_mode && resp2.day_or_night_mode == 2);
    CHECK(resp2.has_screen_info && strcmp(resp2.screen_info, "1664_736_240") == 0);

    /* 3. AuthConfirm */
    const uint8_t fake_cipher[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    iccoa_pb_auth_confirm_t ac = { fake_cipher, sizeof(fake_cipher) }, ac2;
    CHECK(iccoa_pb_encode_auth_confirm(&ac, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_auth_confirm(buf, len, &ac2) == ICCOA_OK);
    CHECK(ac2.cipher_len == sizeof(fake_cipher) && memcmp(ac2.cipher, fake_cipher, sizeof(fake_cipher)) == 0);

    /* 4. Heartbeat */
    iccoa_pb_heartbeat_t hb = { 1730000000123ULL }, hb2;
    CHECK(iccoa_pb_encode_heartbeat(&hb, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_heartbeat(buf, len, &hb2) == ICCOA_OK);
    CHECK(hb2.timestamp == hb.timestamp);

    /* 5-6. GetUCarConfigRequest / Response (explicit isSupportHevc=false!) */
    iccoa_pb_get_ucar_config_req_t cfg_req = { 0 }, cfg_req2;
    CHECK(iccoa_pb_encode_get_ucar_config_req(&cfg_req, buf, sizeof(buf), &len) == ICCOA_OK && len == 0);
    CHECK(iccoa_pb_decode_get_ucar_config_req(buf, len, &cfg_req2) == ICCOA_OK);

    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    iccoa_pb_get_ucar_config_res_t cres, cres2;
    iccoa_pb_get_ucar_config_res_from_config(&cres, &cfg);
    CHECK(iccoa_pb_encode_get_ucar_config_res(&cres, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_get_ucar_config_res(buf, len, &cres2) == ICCOA_OK);
    CHECK(cres2.screen_width == 1664 && cres2.screen_height == 736 && cres2.dpi == 240);
    CHECK(cres2.video_display_width == 1664 && cres2.video_display_height == 736 && cres2.fps == 30);
    CHECK(cres2.has_is_support_hevc && cres2.is_support_hevc == false);
    CHECK(cres2.has_work_modes && cres2.work_modes == 1);
    CHECK(cres2.has_real_dpi && cres2.real_dpi == 240);
    CHECK(strcmp(ICCOA_SDK_VERSION, "v1.5.1-touareg-qnx") == 0);
    CHECK(strcmp(cfg.sdk_version, "v1.5.1-touareg-qnx") == 0);

    /* 7-8. Foreground / Background */
    iccoa_pb_car_foreground_t fg = { 9988776655ULL }, fg2;
    CHECK(iccoa_pb_encode_car_foreground(&fg, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_car_foreground(buf, len, &fg2) == ICCOA_OK && fg2.timestamp == fg.timestamp);
    iccoa_pb_car_background_t bg = { 1122334455ULL }, bg2;
    CHECK(iccoa_pb_encode_car_background(&bg, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_car_background(buf, len, &bg2) == ICCOA_OK && bg2.timestamp == bg.timestamp);

    /* 9. NotifyMirrorState(7) */
    iccoa_pb_notify_mirror_state_t ms = { ICCOA_MIRROR_DISCONNECT_LINK }, ms2;
    CHECK(iccoa_pb_encode_notify_mirror_state(&ms, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_mirror_state(buf, len, &ms2) == ICCOA_OK && ms2.mirror_state == 1);

    /* 10. NotifyAudioPlayerState(8) */
    iccoa_pb_notify_audio_player_state_t ap, ap2;
    memset(&ap, 0, sizeof(ap));
    ap.type = ICCOA_AUDIO_TTS; ap.state = ICCOA_AUDIO_STATE_START;
    ap.sample_rate = 48000; ap.channel_mask = ICCOA_CH_MONO;
    ap.encoding_format = ICCOA_ENC_PCM_16BIT;
    ap.has_mime_type = true; snprintf(ap.mime_type, sizeof(ap.mime_type), "audio/raw");
    CHECK(iccoa_pb_encode_notify_audio_player_state(&ap, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_audio_player_state(buf, len, &ap2) == ICCOA_OK);
    CHECK(ap2.type == 6 && ap2.state == 0 && ap2.sample_rate == 48000 && strcmp(ap2.mime_type, "audio/raw") == 0);

    /* 11. NotifyMicrophoneState(6) */
    iccoa_pb_notify_mic_state_t mic = { true, 16000, ICCOA_CH_MONO, ICCOA_ENC_PCM_16BIT }, mic2;
    CHECK(iccoa_pb_encode_notify_mic_state(&mic, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_mic_state(buf, len, &mic2) == ICCOA_OK);
    CHECK(mic2.state == true && mic2.sample_rate == 16000 && mic2.channel_mask == 1 && mic2.encoding_format == 2);

    /* 12. NotifyPhoneState(9) */
    iccoa_pb_notify_phone_state_t ps, ps2;
    memset(&ps, 0, sizeof(ps));
    ps.cs = ICCOA_CALL_ACTIVE; ps.is_screen_locked = false;
    ps.is_wechat_qq_call = true; ps.is_voice_assistant_active = true;
    ps.has_is_low_power = true; ps.is_low_power = false;
    ps.has_is_overheat = true; ps.is_overheat = true;
    CHECK(iccoa_pb_encode_notify_phone_state(&ps, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_phone_state(buf, len, &ps2) == ICCOA_OK);
    CHECK(ps2.cs == ICCOA_CALL_ACTIVE && ps2.is_wechat_qq_call && ps2.is_voice_assistant_active);
    CHECK(ps2.has_is_low_power && !ps2.is_low_power && ps2.has_is_overheat && ps2.is_overheat);

    /* 13. CallInfo(34) */
    iccoa_pb_call_info_t ci, ci2;
    memset(&ci, 0, sizeof(ci));
    ci.call_state = ICCOA_CALL_INCOMING;
    snprintf(ci.number, sizeof(ci.number), "13800138000");
    snprintf(ci.name, sizeof(ci.name), "Alice");
    ci.is_ip_call = true; ci.is_need_show_floating_window = true;
    ci.connected_time = 120; ci.in_call_app_id = 42;
    CHECK(iccoa_pb_encode_call_info(&ci, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_call_info(buf, len, &ci2) == ICCOA_OK);
    CHECK(ci2.call_state == ICCOA_CALL_INCOMING && strcmp(ci2.number, "13800138000") == 0);
    CHECK(strcmp(ci2.name, "Alice") == 0 && ci2.is_ip_call && ci2.connected_time == 120);

    /* 14. NotifyMusicInfo(10) */
    const uint8_t fake_png[] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A };
    iccoa_pb_notify_music_info_t mi, mi2;
    memset(&mi, 0, sizeof(mi));
    snprintf(mi.artist_name, sizeof(mi.artist_name), "Jay Chou");
    snprintf(mi.album_name, sizeof(mi.album_name), "Fantasy");
    snprintf(mi.title, sizeof(mi.title), "Nunchucks");
    mi.playing_times_ms = 240000ULL;
    mi.playing_current_time_ms = 35000;
    mi.is_favorite = true; mi.is_playing = true;
    mi.has_cover_art_bitmap = true; mi.cover_art_bitmap = fake_png; mi.cover_art_bitmap_len = sizeof(fake_png);
    mi.has_id = true; mi.id = 777;
    CHECK(iccoa_pb_encode_notify_music_info(&mi, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_music_info(buf, len, &mi2) == ICCOA_OK);
    CHECK(strcmp(mi2.artist_name, "Jay Chou") == 0 && strcmp(mi2.title, "Nunchucks") == 0);
    CHECK(mi2.playing_times_ms == 240000ULL && mi2.playing_current_time_ms == 35000 && mi2.is_playing);
    CHECK(mi2.has_cover_art_bitmap && mi2.cover_art_bitmap_len == sizeof(fake_png));
    CHECK(memcmp(mi2.cover_art_bitmap, fake_png, sizeof(fake_png)) == 0 && mi2.has_id && mi2.id == 777);

    /* 15. NotifyNavigationInfo(11) */
    const uint8_t icon_bytes[] = { 0xDE, 0xAD, 0xBE, 0xEF };
    iccoa_pb_notify_nav_info_t ni, ni2;
    memset(&ni, 0, sizeof(ni));
    ni.is_navigating = true;
    ni.direction_icon = icon_bytes; ni.direction_icon_len = sizeof(icon_bytes);
    snprintf(ni.distance, sizeof(ni.distance), "350");
    snprintf(ni.distance_unit, sizeof(ni.distance_unit), "m");
    snprintf(ni.operation, sizeof(ni.operation), "turn_right");
    snprintf(ni.where, sizeof(ni.where), "ChangAn Ave");
    snprintf(ni.title1, sizeof(ni.title1), "350m");
    snprintf(ni.title2, sizeof(ni.title2), "Exit 2");
    CHECK(iccoa_pb_encode_notify_nav_info(&ni, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_notify_nav_info(buf, len, &ni2) == ICCOA_OK);
    CHECK(ni2.is_navigating && ni2.direction_icon_len == sizeof(icon_bytes));
    CHECK(memcmp(ni2.direction_icon, icon_bytes, sizeof(icon_bytes)) == 0);
    CHECK(strcmp(ni2.distance, "350") == 0 && strcmp(ni2.where, "ChangAn Ave") == 0 && strcmp(ni2.title2, "Exit 2") == 0);

    /* 16. CustomKeyEvent(12) */
    iccoa_pb_custom_key_event_t ke = { 2, ICCOA_KEY_VR_START, 0, 1730000005000ULL }, ke2;
    CHECK(iccoa_pb_encode_custom_key_event(&ke, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_custom_key_event(buf, len, &ke2) == ICCOA_OK);
    CHECK(ke2.action == 2 && ke2.keycode == 8107 && ke2.timestamp == 1730000005000ULL);

    /* 17. NotifySwitchDayOrNight(15) */
    iccoa_pb_switch_day_night_t dn = { ICCOA_DAY_NIGHT_NIGHT }, dn2;
    CHECK(iccoa_pb_encode_switch_day_night(&dn, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_switch_day_night(buf, len, &dn2) == ICCOA_OK && dn2.mode == 2);

    /* 18. Disconnect(23) */
    iccoa_pb_disconnect_t dc = { 0 }, dc2;
    CHECK(iccoa_pb_encode_disconnect(&dc, buf, sizeof(buf), &len) == ICCOA_OK && len == 0);
    CHECK(iccoa_pb_decode_disconnect(buf, len, &dc2) == ICCOA_OK);

    /* 19. SENSOR Gps(1) */
    iccoa_pb_sensor_gps_t gps = { 52.5, 39.908722, 116.397499, 1, 12, 85, 180, 11, 16, 1730000009000ULL }, gps2;
    CHECK(iccoa_pb_encode_sensor_gps(&gps, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_sensor_gps(buf, len, &gps2) == ICCOA_OK);
    CHECK(fabs(gps2.altitude - 52.5) < 1e-9 && fabs(gps2.latitude - 39.908722) < 1e-9 && fabs(gps2.longitude - 116.397499) < 1e-9);
    CHECK(gps2.speed == 85 && gps2.heading == 180 && gps2.sats_used == 11 && gps2.timestamp == 1730000009000ULL);

    /* 20. SENSOR Lights(2) */
    iccoa_pb_sensor_lights_t lt = { true, false, true, false, true }, lt2;
    CHECK(iccoa_pb_encode_sensor_lights(&lt, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_sensor_lights(buf, len, &lt2) == ICCOA_OK);
    CHECK(lt2.low_beam_on && !lt2.high_beam_on && lt2.clearance_lamp_on && !lt2.backup_lamp_on && lt2.stop_lamp_on);

    /* 21. SENSOR GearInfo(6) */
    iccoa_pb_sensor_gear_info_t gr = { ICCOA_GEAR_DRIVE, 64 }, gr2;
    CHECK(iccoa_pb_encode_sensor_gear_info(&gr, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_sensor_gear_info(buf, len, &gr2) == ICCOA_OK);
    CHECK(gr2.gear == ICCOA_GEAR_DRIVE && gr2.speed == 64);

    /* 22. SENSOR LightSensorInfo(7) */
    iccoa_pb_sensor_light_t ls = { 100000.0, 0.5, 420.25 }, ls2;
    CHECK(iccoa_pb_encode_sensor_light(&ls, buf, sizeof(buf), &len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_sensor_light(buf, len, &ls2) == ICCOA_OK);
    CHECK(fabs(ls2.max_lux - 100000.0) < 1e-9 && fabs(ls2.min_lux - 0.5) < 1e-9 && fabs(ls2.current_lux - 420.25) < 1e-9);
}

/* ============================================================================
 * 3. AES-128-GCM Multi-Segment, Tamper Rejection & 0-Byte Passthrough
 * ============================================================================ */

static void test_aes_gcm_and_zero_passthrough(void) {
    iccoa_crypto_ctx_t ctx;
    CHECK(iccoa_crypto_init(&ctx, NULL) == ICCOA_OK);

    uint8_t key[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    const uint8_t pt[] = "Hello ICCOA CarLink AES-128-GCM on VW Touareg P2878!";
    uint8_t enc[256], dec[256];
    size_t enc_len = 0, dec_len = 0;

    /* Single-segment roundtrip */
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key, pt, sizeof(pt) - 1, enc, sizeof(enc), &enc_len) == ICCOA_OK);
    CHECK(enc_len == (sizeof(pt) - 1) + ICCOA_GCM_FRAME_OVERHEAD);
    CHECK(iccoa_rd_be32(enc) == 12u);
    CHECK(iccoa_rd_be32(enc + 16) == (uint32_t)((sizeof(pt) - 1) + 16u));
    CHECK(iccoa_gcm_decrypt_payload(key, enc, enc_len, dec, sizeof(dec), &dec_len) == ICCOA_OK);
    CHECK(dec_len == sizeof(pt) - 1 && memcmp(dec, pt, dec_len) == 0);

    /* Multi-segment concatenation (3 separate segments) */
    uint8_t multi[512];
    size_t mpos = 0, seg_len = 0;
    const char *s1 = "Segment-1|";
    const char *s2 = "Segment-2-Longer-Payload|";
    const char *s3 = "End";
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key, (const uint8_t *)s1, strlen(s1), multi + mpos, sizeof(multi) - mpos, &seg_len) == ICCOA_OK);
    mpos += seg_len;
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key, (const uint8_t *)s2, strlen(s2), multi + mpos, sizeof(multi) - mpos, &seg_len) == ICCOA_OK);
    mpos += seg_len;
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key, (const uint8_t *)s3, strlen(s3), multi + mpos, sizeof(multi) - mpos, &seg_len) == ICCOA_OK);
    mpos += seg_len;
    CHECK(iccoa_gcm_decrypt_payload(key, multi, mpos, dec, sizeof(dec), &dec_len) == ICCOA_OK);
    const char *expected = "Segment-1|Segment-2-Longer-Payload|End";
    CHECK(dec_len == strlen(expected) && memcmp(dec, expected, dec_len) == 0);

    /* Tamper detection: flip bit in IV, ciphertext, and tag */
    enc[6] ^= 0x80u; /* IV */
    CHECK(iccoa_gcm_decrypt_payload(key, enc, enc_len, dec, sizeof(dec), &dec_len) == ICCOA_ERR_CRYPTO);
    enc[6] ^= 0x80u;
    enc[22] ^= 0x01u; /* CT */
    CHECK(iccoa_gcm_decrypt_payload(key, enc, enc_len, dec, sizeof(dec), &dec_len) == ICCOA_ERR_CRYPTO);
    enc[22] ^= 0x01u;
    enc[enc_len - 1] ^= 0x40u; /* TAG */
    CHECK(iccoa_gcm_decrypt_payload(key, enc, enc_len, dec, sizeof(dec), &dec_len) == ICCOA_ERR_CRYPTO);
    enc[enc_len - 1] ^= 0x40u;

    /* 0-byte payload passthrough (CRITICAL AUDITED RULE) */
    size_t zero_out = 999;
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key, NULL, 0, enc, sizeof(enc), &zero_out) == ICCOA_OK);
    CHECK(zero_out == 0);
    zero_out = 999;
    CHECK(iccoa_gcm_decrypt_payload(key, NULL, 0, dec, sizeof(dec), &zero_out) == ICCOA_OK);
    CHECK(zero_out == 0);

    /* Full UCar message 0-byte body passthrough (Disconnect method=23) */
    uint8_t disc_pkt[20], disc_enc[64], disc_dec[64];
    iccoa_ucar_header_t dh;
    memset(&dh, 0, sizeof(dh));
    dh.seq = 7; dh.timestamp = 1730000100u;
    dh.source = ICCOA_SRC_CAR; dh.data_format = ICCOA_FMT_PB3;
    dh.msg_type = ICCOA_MSG_SEND_SYNC; dh.category = ICCOA_CAT_CONTROL;
    dh.method = ICCOA_CTRL_DISCONNECT;
    size_t plen = 0, elen = 0, dlen = 0;
    CHECK(iccoa_ucar_build_packet(disc_pkt, sizeof(disc_pkt), &dh, NULL, 0, &plen) == ICCOA_OK && plen == 20u);
    CHECK(iccoa_ucar_encrypt_message(&ctx, key, disc_pkt, plen, disc_enc, sizeof(disc_enc), &elen) == ICCOA_OK);
    CHECK(elen == 20u && memcmp(disc_pkt, disc_enc, 20u) == 0);
    CHECK(iccoa_ucar_decrypt_message(key, disc_enc, elen, disc_dec, sizeof(disc_dec), &dlen) == ICCOA_OK);
    CHECK(dlen == 20u && memcmp(disc_pkt, disc_dec, 20u) == 0);

    /* Full UCar message non-empty encrypt/decrypt (Heartbeat) */
    uint8_t hb_pb[32], hb_pkt[64], hb_enc[128], hb_dec[128];
    size_t hb_pb_len = 0;
    iccoa_pb_heartbeat_t hb = { 1730000200000ULL };
    CHECK(iccoa_pb_encode_heartbeat(&hb, hb_pb, sizeof(hb_pb), &hb_pb_len) == ICCOA_OK);
    dh.method = ICCOA_CTRL_HEARTBEAT; dh.msg_type = ICCOA_MSG_SEND;
    CHECK(iccoa_ucar_build_packet(hb_pkt, sizeof(hb_pkt), &dh, hb_pb, hb_pb_len, &plen) == ICCOA_OK);
    CHECK(iccoa_ucar_encrypt_message(&ctx, key, hb_pkt, plen, hb_enc, sizeof(hb_enc), &elen) == ICCOA_OK);
    CHECK(elen == plen + ICCOA_GCM_FRAME_OVERHEAD);
    iccoa_ucar_header_t eh;
    CHECK(iccoa_ucar_unpack_header(hb_enc, &eh) == ICCOA_OK && eh.total_len == elen);
    CHECK(iccoa_ucar_decrypt_message(key, hb_enc, elen, hb_dec, sizeof(hb_dec), &dlen) == ICCOA_OK);
    CHECK(dlen == plen && memcmp(hb_dec, hb_pkt, plen) == 0);

    iccoa_crypto_free(&ctx);
}

/* ============================================================================
 * 4. Full Phone <-> Car Bidirectional Auth Handshake (First + Quick + Reload)
 * ============================================================================ */

static int build_phone_auth_request(iccoa_crypto_ctx_t *phone_rng,
                                    const iccoa_p256_keypair_t *phone_auth,
                                    const iccoa_p256_keypair_t *phone_eph,
                                    const uint8_t na[32],
                                    const char *pin,
                                    const char *device_id,
                                    const char *model,
                                    bool normal_mode,
                                    bool user_confirmed,
                                    uint32_t seq,
                                    uint8_t *out_pkt, size_t out_cap, size_t *out_len) {
    iccoa_pb_auth_request_t req;
    memset(&req, 0, sizeof(req));
    req.version = ICCOA_PROTO_VER_1_7; /* S26U One UI 8.5 3.2.00.38 sends 1793 (0x0701) */
    memcpy(req.agreement_pk, phone_eph->pub, 64);
    req.agreement_pk_len = 64;
    memcpy(req.random, na, 32);
    req.random_len = 32;
    size_t id_len = strlen(device_id);
    memcpy(req.id, device_id, id_len);
    req.id_len = id_len;
    snprintf(req.model, sizeof(req.model), "%s", model);
    req.user_confirmed = user_confirmed;
    req.has_work_modes = true;
    req.work_modes = 781; /* S26U 3.2.00.38 workModes = 0x030D; must intersect & 0x01 -> 1 */

    if (normal_mode) {
        memcpy(req.auth_pk, phone_auth->pub, 64);
        req.auth_pk_len = 64;
        int rc = iccoa_crypto_pin_hmac((const uint8_t *)pin, strlen(pin),
                                       na, 32, phone_auth->pub, 64,
                                       req.auth_pk_hmac);
        if (rc != ICCOA_OK) return rc;
        req.auth_pk_hmac_len = 32;
    }

    uint8_t to_sign[96];
    memcpy(to_sign, phone_eph->pub, 64);
    memcpy(to_sign + 64, na, 32);
    int rc = iccoa_crypto_ecdsa_sign(phone_rng, phone_auth, to_sign, sizeof(to_sign),
                                     req.agreement_pk_sig, sizeof(req.agreement_pk_sig),
                                     &req.agreement_pk_sig_len);
    if (rc != ICCOA_OK) return rc;

    uint8_t pb[512];
    size_t pb_len = 0;
    rc = iccoa_pb_encode_auth_request(&req, pb, sizeof(pb), &pb_len);
    if (rc != ICCOA_OK) return rc;

    iccoa_ucar_header_t h;
    memset(&h, 0, sizeof(h));
    h.seq = seq; h.timestamp = 1730000500u;
    h.source = ICCOA_SRC_PHONE; h.data_format = ICCOA_FMT_PB3;
    h.msg_type = ICCOA_MSG_REQ; h.category = ICCOA_CAT_AUTH;
    h.method = ICCOA_AUTH_METHOD_REQUEST;
    return iccoa_ucar_build_packet(out_pkt, out_cap, &h, pb, pb_len, out_len);
}

static void test_full_auth_handshake_and_persistence(void) {
    /* Temporary persistence folder inside current temp/build dir */
    const char *tmp_dir = "./test_iccoa_persist_tmp";
    remove("./test_iccoa_persist_tmp/car_id.bin");
    remove("./test_iccoa_persist_tmp/car_key.bin");
    remove("./test_iccoa_persist_tmp/peers.bin");

    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", tmp_dir);
    cfg.day_night_mode = ICCOA_DAY_NIGHT_NIGHT;

    iccoa_crypto_ctx_t car_crypto, phone_crypto;
    CHECK(iccoa_crypto_init(&car_crypto, tmp_dir) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);

    iccoa_auth_session_t sess;
    CHECK(iccoa_auth_session_init(&sess, &car_crypto, &cfg) == ICCOA_OK);

    /* Generate simulated Samsung S26 Ultra long-term key */
    iccoa_p256_keypair_t s26u_auth, s26u_eph;
    uint8_t na[32];
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &s26u_auth) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &s26u_eph) == ICCOA_OK);
    CHECK(iccoa_crypto_random(&phone_crypto, na, sizeof(na)) == ICCOA_OK);

    uint8_t req_pkt[1024], resp_pkt[1024];
    size_t req_len = 0, resp_len = 0;

    /* Case A: Unknown phone tries QUICK reconnect -> Car returns result=1 (NEED_NORMAL) */
    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, cfg.usb_pin,
                                   "S26U_DEV_001", "SM-S9480", false, false, 1,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_ERR_AUTH_NEED_NORMAL);
    CHECK(resp_len > 20u);
    iccoa_ucar_header_t rh;
    iccoa_pb_auth_response_t ar;
    CHECK(iccoa_ucar_unpack_header(resp_pkt, &rh) == ICCOA_OK && rh.seq == 1 && rh.method == 2);
    CHECK(iccoa_pb_decode_auth_response(resp_pkt + 20, resp_len - 20, &ar) == ICCOA_OK);
    CHECK(ar.version == 1281 && ar.result == ICCOA_AUTH_RES_NEED_NORMAL_PROCEDURE);
    CHECK(ar.has_work_modes && ar.work_modes == 1 && ar.has_day_or_night_mode && ar.day_or_night_mode == 2);
    CHECK(ar.has_screen_info && strcmp(ar.screen_info, "1664_736_240") == 0);

    /* Case B: Wrong PIN during first pairing -> Car rejects with ICCOA_ERR_AUTH_PIN + result=3 */
    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, "WRONGPIN",
                                   "S26U_DEV_001", "SM-S9480", true, true, 2,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_ERR_AUTH_PIN);
    CHECK(iccoa_pb_decode_auth_response(resp_pkt + 20, resp_len - 20, &ar) == ICCOA_OK);
    CHECK(ar.result == ICCOA_AUTH_RES_INTERNAL_ERROR);

    /* Case C: Valid First Pairing (Normal Procedure) */
    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, cfg.usb_pin,
                                   "S26U_DEV_001", "SM-S9480", true, true, 3,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);
    CHECK(iccoa_ucar_unpack_header(resp_pkt, &rh) == ICCOA_OK && rh.seq == 3 && rh.msg_type == ICCOA_MSG_RES);
    CHECK(iccoa_pb_decode_auth_response(resp_pkt + 20, resp_len - 20, &ar) == ICCOA_OK);
    CHECK(ar.result == 0 && ar.version == 1281 && ar.auth_pk_len == 64 && ar.auth_pk_hmac_len == 32);
    CHECK(ar.agreement_pk_len == 64 && ar.agreement_pk_sig_len > 0 && ar.random_len == 32);
    CHECK(ar.has_work_modes && ar.work_modes == 1 && strcmp(ar.screen_info, "1664_736_240") == 0);

    /* Phone verifies Car's PIN HMAC(pin, Nb||Na, car_auth_pk||phone_auth_pk) */
    uint8_t nonce_pair[64], pk_pair[128], expected_car_hmac[32];
    memcpy(nonce_pair, ar.random, 32); memcpy(nonce_pair + 32, na, 32);
    memcpy(pk_pair, ar.auth_pk, 64); memcpy(pk_pair + 64, s26u_auth.pub, 64);
    CHECK(iccoa_crypto_pin_hmac((const uint8_t *)cfg.usb_pin, strlen(cfg.usb_pin),
                                nonce_pair, 64, pk_pair, 128, expected_car_hmac) == ICCOA_OK);
    CHECK(iccoa_crypto_ct_equal(expected_car_hmac, ar.auth_pk_hmac, 32));

    /* Phone verifies Car's ECDSA-SHA256(car_auth_pk, car_eph||phone_eph||Nb||Na) */
    uint8_t car_signed[192];
    memcpy(car_signed + 0, ar.agreement_pk, 64);
    memcpy(car_signed + 64, s26u_eph.pub, 64);
    memcpy(car_signed + 128, ar.random, 32);
    memcpy(car_signed + 160, na, 32);
    CHECK(iccoa_crypto_ecdsa_verify(ar.auth_pk, car_signed, sizeof(car_signed),
                                    ar.agreement_pk_sig, ar.agreement_pk_sig_len) == ICCOA_OK);

    /* Phone derives its own session key & asserts exact match with Car */
    uint8_t phone_shared[32], phone_sk[16];
    CHECK(iccoa_crypto_ecdh_shared(&phone_crypto, &s26u_eph, ar.agreement_pk, phone_shared) == ICCOA_OK);
    CHECK(iccoa_crypto_derive_session_key(phone_shared, na, ar.random, phone_sk) == ICCOA_OK);
    CHECK(sess.has_session_key && memcmp(phone_sk, sess.session_key, 16) == 0);
    CHECK(!sess.was_quick_reconnect);

    /* Phone sends encrypted AuthConfirm */
    const char *cinfo = "{\"ver\":1281,\"model\":\"SM-S9480\"}";
    uint8_t c_enc[128], c_pb[160], c_pkt[200];
    size_t c_enc_len = 0, c_pb_len = 0, c_pkt_len = 0;
    CHECK(iccoa_gcm_encrypt_payload(&phone_crypto, phone_sk,
                                    (const uint8_t *)cinfo, strlen(cinfo),
                                    c_enc, sizeof(c_enc), &c_enc_len) == ICCOA_OK);
    iccoa_pb_auth_confirm_t ac = { c_enc, c_enc_len };
    CHECK(iccoa_pb_encode_auth_confirm(&ac, c_pb, sizeof(c_pb), &c_pb_len) == ICCOA_OK);
    iccoa_ucar_header_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.seq = 4; ch.timestamp = 1730000501u;
    ch.source = ICCOA_SRC_PHONE; ch.data_format = ICCOA_FMT_PB3;
    ch.msg_type = ICCOA_MSG_SEND; ch.category = ICCOA_CAT_AUTH;
    ch.method = ICCOA_AUTH_METHOD_CONFIRM;
    CHECK(iccoa_ucar_build_packet(c_pkt, sizeof(c_pkt), &ch, c_pb, c_pb_len, &c_pkt_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, c_pkt, c_pkt_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);
    CHECK(resp_len == 0 && sess.confirmed && strcmp(sess.connection_info, cinfo) == 0);

    /* Save car identity values to verify reboot persistence */
    uint8_t saved_car_id[6], saved_car_pub[64];
    memcpy(saved_car_id, car_crypto.car_id_bytes, 6);
    memcpy(saved_car_pub, car_crypto.car_auth_key.pub, 64);

    /* Case D: Simulate Reboot -> reload car_id.bin + car_key.bin + peers.bin -> Quick Reconnect! */
    iccoa_crypto_free(&car_crypto);
    iccoa_config_t cfg2;
    iccoa_config_init_defaults(&cfg2);
    snprintf(cfg2.persist_dir, sizeof(cfg2.persist_dir), "%s", tmp_dir);
    CHECK(iccoa_crypto_init(&car_crypto, tmp_dir) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg2) == ICCOA_OK);
    CHECK(memcmp(car_crypto.car_id_bytes, saved_car_id, 6) == 0);
    CHECK(memcmp(car_crypto.car_auth_key.pub, saved_car_pub, 64) == 0);
    CHECK(car_crypto.peer_count == 1);

    CHECK(iccoa_auth_session_init(&sess, &car_crypto, &cfg2) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &s26u_eph) == ICCOA_OK);
    CHECK(iccoa_crypto_random(&phone_crypto, na, sizeof(na)) == ICCOA_OK);

    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, cfg2.usb_pin,
                                   "S26U_DEV_001", "SM-S9480", false, false, 10,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);
    CHECK(iccoa_pb_decode_auth_response(resp_pkt + 20, resp_len - 20, &ar) == ICCOA_OK);
    CHECK(ar.result == 0 && ar.auth_pk_len == 0 && ar.auth_pk_hmac_len == 0 && ar.agreement_pk_len == 64);

    /* Phone verifies Car's signature using saved_car_pub from Case C! */
    memcpy(car_signed + 0, ar.agreement_pk, 64);
    memcpy(car_signed + 64, s26u_eph.pub, 64);
    memcpy(car_signed + 128, ar.random, 32);
    memcpy(car_signed + 160, na, 32);
    CHECK(iccoa_crypto_ecdsa_verify(saved_car_pub, car_signed, sizeof(car_signed),
                                    ar.agreement_pk_sig, ar.agreement_pk_sig_len) == ICCOA_OK);
    CHECK(iccoa_crypto_ecdh_shared(&phone_crypto, &s26u_eph, ar.agreement_pk, phone_shared) == ICCOA_OK);
    CHECK(iccoa_crypto_derive_session_key(phone_shared, na, ar.random, phone_sk) == ICCOA_OK);
    CHECK(memcmp(phone_sk, sess.session_key, 16) == 0 && sess.was_quick_reconnect);

    /* Case E: Multi-device check (2nd phone pairs, then 1st phone reconnects with allow_direct_connect=false -> result=2) */
    iccoa_p256_keypair_t phone2_auth, phone2_eph;
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone2_auth) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone2_eph) == ICCOA_OK);
    CHECK(build_phone_auth_request(&phone_crypto, &phone2_auth, &phone2_eph, na, cfg2.usb_pin,
                                   "PHONE2_DEV", "Xiaomi15", true, true, 11,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);
    CHECK(car_crypto.peer_count == 2);

    sess.cfg.allow_direct_connect = false;
    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, cfg2.usb_pin,
                                   "S26U_DEV_001", "SM-S9480", false, false, 12,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_ERR_AUTH_NEED_CONFIRM);
    CHECK(iccoa_pb_decode_auth_response(resp_pkt + 20, resp_len - 20, &ar) == ICCOA_OK);
    CHECK(ar.result == ICCOA_AUTH_RES_NEED_USER_CONFIRM);

    /* With user_confirmed=true it succeeds */
    CHECK(build_phone_auth_request(&phone_crypto, &s26u_auth, &s26u_eph, na, cfg2.usb_pin,
                                   "S26U_DEV_001", "SM-S9480", false, true, 13,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);

    iccoa_crypto_free(&car_crypto);
    iccoa_crypto_free(&phone_crypto);
    remove("./test_iccoa_persist_tmp/car_id.bin");
    remove("./test_iccoa_persist_tmp/car_key.bin");
    remove("./test_iccoa_persist_tmp/peers.bin");
#ifdef _WIN32
    _rmdir("./test_iccoa_persist_tmp");
#endif
}

/* ============================================================================
 * 5. Cross-Verification CLI Mode (for independent Python cryptography check)
 * ============================================================================ */

static int hex_to_bytes(const char *hex, uint8_t *out, size_t max_len, size_t *out_len) {
    size_t slen = strlen(hex);
    if ((slen & 1u) != 0 || slen / 2u > max_len) return -1;
    for (size_t i = 0; i < slen / 2u; i++) {
        unsigned int v = 0;
        if (sscanf(hex + i * 2u, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    *out_len = slen / 2u;
    return 0;
}

static void print_hex(const char *label, const uint8_t *data, size_t len) {
    printf("%s=", label);
    for (size_t i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
    printf("\n");
}

static int run_cross_check_cli(int argc, char **argv) {
    /* Expected args:
     * --cross-check <car_priv_hex> <phone_priv_hex> <na_hex> <nb_hex> <pin> <iv_hex> <pt_hex> <py_sig_hex>
     */
    if (argc != 10) {
        fprintf(stderr, "Usage: --cross-check car_priv phone_priv na nb pin iv pt py_sig\n");
        return 2;
    }
    uint8_t car_priv[32], phone_priv[32], na[32], nb[32], iv[12], pt[256], py_sig[128];
    size_t l1=0, l2=0, l3=0, l4=0, l5=0, l6=0, l7=0;
    if (hex_to_bytes(argv[2], car_priv, sizeof(car_priv), &l1) != 0 || l1 != 32) return 3;
    if (hex_to_bytes(argv[3], phone_priv, sizeof(phone_priv), &l2) != 0 || l2 != 32) return 4;
    if (hex_to_bytes(argv[4], na, sizeof(na), &l3) != 0 || l3 != 32) return 5;
    if (hex_to_bytes(argv[5], nb, sizeof(nb), &l4) != 0 || l4 != 32) return 6;
    const char *pin = argv[6];
    if (hex_to_bytes(argv[7], iv, sizeof(iv), &l5) != 0 || l5 != 12) return 7;
    if (hex_to_bytes(argv[8], pt, sizeof(pt), &l6) != 0) return 8;
    if (hex_to_bytes(argv[9], py_sig, sizeof(py_sig), &l7) != 0) return 9;

    iccoa_crypto_ctx_t ctx;
    if (iccoa_crypto_init(&ctx, NULL) != ICCOA_OK) return 10;

    iccoa_p256_keypair_t car_kp, phone_kp;
    if (iccoa_crypto_p256_from_priv(&ctx, car_priv, &car_kp) != ICCOA_OK) return 11;
    if (iccoa_crypto_p256_from_priv(&ctx, phone_priv, &phone_kp) != ICCOA_OK) return 12;

    uint8_t shared[32], sk[16], req_hmac[32], resp_hmac[32];
    if (iccoa_crypto_ecdh_shared(&ctx, &car_kp, phone_kp.pub, shared) != ICCOA_OK) return 13;
    if (iccoa_crypto_derive_session_key(shared, na, nb, sk) != ICCOA_OK) return 14;
    if (iccoa_crypto_pin_hmac((const uint8_t *)pin, strlen(pin), na, 32, phone_kp.pub, 64, req_hmac) != ICCOA_OK) return 15;

    uint8_t nb_na[64], pk_pair[128];
    memcpy(nb_na, nb, 32); memcpy(nb_na + 32, na, 32);
    memcpy(pk_pair, car_kp.pub, 64); memcpy(pk_pair + 64, phone_kp.pub, 64);
    if (iccoa_crypto_pin_hmac((const uint8_t *)pin, strlen(pin), nb_na, 64, pk_pair, 128, resp_hmac) != ICCOA_OK) return 16;

    /* Verify Python's ECDSA signature over (phone_pub || na) */
    uint8_t msg_phone[96];
    memcpy(msg_phone, phone_kp.pub, 64); memcpy(msg_phone + 64, na, 32);
    int py_sig_ok = (iccoa_crypto_ecdsa_verify(phone_kp.pub, msg_phone, sizeof(msg_phone), py_sig, l7) == ICCOA_OK);

    /* Sign (car_pub || phone_pub || nb || na) in C for Python to verify */
    uint8_t msg_car[192], c_sig[128];
    size_t c_sig_len = 0;
    memcpy(msg_car + 0, car_kp.pub, 64);
    memcpy(msg_car + 64, phone_kp.pub, 64);
    memcpy(msg_car + 128, nb, 32);
    memcpy(msg_car + 160, na, 32);
    if (iccoa_crypto_ecdsa_sign(&ctx, &car_kp, msg_car, sizeof(msg_car), c_sig, sizeof(c_sig), &c_sig_len) != ICCOA_OK) return 17;

    /* Deterministic AES-128-GCM framed encrypt */
    uint8_t gcm_frame[320];
    size_t gcm_len = 0;
    if (iccoa_gcm_encrypt_payload_with_iv(sk, iv, 12, pt, l6, gcm_frame, sizeof(gcm_frame), &gcm_len) != ICCOA_OK) return 18;

    /* ACK header */
    uint8_t ack[20];
    if (iccoa_build_ack_header(ack, 42u, 1730000000u) != ICCOA_OK) return 19;

    print_hex("car_pub", car_kp.pub, 64);
    print_hex("phone_pub", phone_kp.pub, 64);
    print_hex("shared", shared, 32);
    print_hex("session_key", sk, 16);
    print_hex("req_hmac", req_hmac, 32);
    print_hex("resp_hmac", resp_hmac, 32);
    printf("py_sig_ok=%d\n", py_sig_ok);
    print_hex("c_sig", c_sig, c_sig_len);
    print_hex("gcm_frame", gcm_frame, gcm_len);
    print_hex("ack_hdr", ack, 20);

    iccoa_crypto_free(&ctx);
    return py_sig_ok ? 0 : 20;
}

static void test_v15_gcm_session_cache(void) {
    iccoa_crypto_ctx_t ctx;
    CHECK(iccoa_crypto_init(&ctx, NULL) == ICCOA_OK);

    iccoa_crypto_gcm_cache_clear();
    uint64_t eh0 = 0, em0 = 0, dh0 = 0, dm0 = 0;
    iccoa_crypto_gcm_cache_get_stats(&eh0, &em0, &dh0, &dm0);

    const uint8_t key_a[16] = {
        0x10, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01
    };
    const uint8_t key_b[16] = {
        0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
        0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF
    };

    /* Simulate 150 KiB album-art cover payload (Qishui music burst) + 20 cached frames on key A */
    const size_t big_len = 150u * 1024u;
    uint8_t *plain = (uint8_t *)malloc(big_len);
    uint8_t *enc   = (uint8_t *)malloc(big_len + 64u);
    uint8_t *dec   = (uint8_t *)malloc(big_len + 64u);
    CHECK(plain != NULL && enc != NULL && dec != NULL);
    for (size_t i = 0; i < big_len; i++) {
        plain[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    }

    for (int round = 0; round < 20; round++) {
        size_t sz = (round == 0) ? big_len : (size_t)(64 + round * 31);
        plain[0] = (uint8_t)round;
        size_t elen = 0u, dlen = 0u;
        CHECK(iccoa_gcm_encrypt_payload(&ctx, key_a, plain, sz, enc, big_len + 64u, &elen) == ICCOA_OK);
        CHECK(iccoa_gcm_decrypt_payload(key_a, enc, elen, dec, big_len + 64u, &dlen) == ICCOA_OK);
        CHECK(dlen == sz && memcmp(dec, plain, sz) == 0);
    }

    uint64_t eh = 0, em = 0, dh = 0, dm = 0;
    iccoa_crypto_gcm_cache_get_stats(&eh, &em, &dh, &dm);
    CHECK((em - em0) == 1u && (eh - eh0) == 19u);
    CHECK((dm - dm0) == 1u && (dh - dh0) == 19u);

    /* Key rotation to key B: cache must invalidate cleanly and reject wrong key */
    for (int round = 0; round < 5; round++) {
        plain[0] = (uint8_t)(0xA0 + round);
        size_t sz = 256u;
        size_t elen = 0u, dlen = 0u;
        CHECK(iccoa_gcm_encrypt_payload(&ctx, key_b, plain, sz, enc, big_len + 64u, &elen) == ICCOA_OK);
        CHECK(iccoa_gcm_decrypt_payload(key_b, enc, elen, dec, big_len + 64u, &dlen) == ICCOA_OK);
        CHECK(dlen == sz && memcmp(dec, plain, sz) == 0);
        if (round == 0) {
            CHECK(iccoa_gcm_decrypt_payload(key_a, enc, elen, dec, big_len + 64u, &dlen) == ICCOA_ERR_CRYPTO);
        }
    }

    iccoa_crypto_gcm_cache_get_stats(&eh, &em, &dh, &dm);
    CHECK((em - em0) == 2u && (eh - eh0) == 23u);
    CHECK((dm - dm0) >= 2u && (dh - dh0) >= 22u);

    /* Explicit cache clear resets state safely and subsequent encrypt/decrypt re-populates cache */
    uint64_t em_pre_clr = em, dm_pre_clr = dm;
    iccoa_crypto_gcm_cache_clear();
    size_t elen = 0u, dlen = 0u;
    CHECK(iccoa_gcm_encrypt_payload(&ctx, key_b, plain, 128u, enc, big_len + 64u, &elen) == ICCOA_OK);
    CHECK(iccoa_gcm_decrypt_payload(key_b, enc, elen, dec, big_len + 64u, &dlen) == ICCOA_OK);
    CHECK(dlen == 128u && memcmp(dec, plain, 128u) == 0);
    iccoa_crypto_gcm_cache_get_stats(&eh, &em, &dh, &dm);
    CHECK(em == em_pre_clr + 1u && dm == dm_pre_clr + 1u);

    free(plain);
    free(enc);
    free(dec);
    iccoa_crypto_free(&ctx);
}

static void test_v2017_auth_alt_pin_fallback(void) {
    iccoa_crypto_ctx_t car_crypto, phone_crypto;
    iccoa_p256_keypair_t phone_auth, phone_eph;
    uint8_t na[32];
    uint8_t req_pkt[1024], resp_pkt[1024];
    size_t req_len = 0, resp_len = 0;

    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);
    CHECK(iccoa_crypto_init(&car_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_init(&phone_crypto, NULL) == ICCOA_OK);
    CHECK(iccoa_crypto_load_or_create_identity(&car_crypto, &cfg) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_auth) == ICCOA_OK);
    CHECK(iccoa_crypto_p256_gen_keypair(&phone_crypto, &phone_eph) == ICCOA_OK);
    CHECK(iccoa_crypto_random(&phone_crypto, na, sizeof(na)) == ICCOA_OK);

    iccoa_auth_session_t sess;
    CHECK(iccoa_auth_session_init(&sess, &car_crypto, &cfg) == ICCOA_OK);
    iccoa_auth_session_set_pin(&sess, "123456");
    iccoa_auth_session_set_alt_pin(&sess, "739184");

    /* Wrong PIN (neither primary nor alt) must fail */
    CHECK(build_phone_auth_request(&phone_crypto, &phone_auth, &phone_eph, na, "999999",
                                   "c39cd3", "Mini", true, true, 1,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_ERR_AUTH_PIN);

    /* Secondary BLE push-PIN must pass */
    CHECK(build_phone_auth_request(&phone_crypto, &phone_auth, &phone_eph, na, "739184",
                                   "c39cd3", "Mini", true, true, 2,
                                   req_pkt, sizeof(req_pkt), &req_len) == ICCOA_OK);
    CHECK(iccoa_auth_handle_packet(&sess, req_pkt, req_len, resp_pkt, sizeof(resp_pkt), &resp_len) == ICCOA_OK);

    iccoa_crypto_free(&car_crypto);
    iccoa_crypto_free(&phone_crypto);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--cross-check") == 0) {
        return run_cross_check_cli(argc, argv);
    }

    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
    printf("=== touareg-iccoa Wave 1 + v1.5 Unit Tests ===\n");
    RUN_TEST(test_crc16_arc_vectors);
    RUN_TEST(test_ucar_header_and_ack);
    RUN_TEST(test_config_pin_and_aoa_serial);
    RUN_TEST(test_pb3_primitives_and_bounds);
    RUN_TEST(test_pb3_all_messages_and_unknown_skip);
    RUN_TEST(test_aes_gcm_and_zero_passthrough);
    RUN_TEST(test_full_auth_handshake_and_persistence);
    RUN_TEST(test_v15_gcm_session_cache);
    RUN_TEST(test_v2017_auth_alt_pin_fallback);
    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
