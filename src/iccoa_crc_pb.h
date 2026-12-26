/**
 * @file iccoa_crc_pb.h
 * @brief CRC-16/ARC, UCar 20-byte header & SEND_SYNC ACK builder, zero-dependency
 *        bounds-safe Protobuf3 codec, and all ICCOA AUTH/CONTROL/SENSOR messages.
 *
 * Verified against official UCarProto.java / MessageHeader.java / Crc16.java / DataFormat.java:
 *   - CRC-16/ARC: init=0x0000, reflected poly=0xA001 (NOT MODBUS 0xFFFF!)
 *   - DataFormat: RAW = 0, PB3 = 1
 *   - SEND_SYNC(3) MUST be acknowledged with 20B unencrypted ACK (cat=7, msg_type=2, fmt=0, method=0, seq=req.seq)
 */
#ifndef ICCOA_CRC_PB_H
#define ICCOA_CRC_PB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. CRC-16/ARC (init=0x0000, reflected poly=0xA001)
 * ============================================================================ */

uint16_t iccoa_crc16_arc(const uint8_t *data, size_t len);

/* ============================================================================
 * 2. UCar 20-Byte Binary Message Header
 * ============================================================================ */

#define ICCOA_UCAR_HEADER_SIZE   20u
#define ICCOA_UCAR_MAX_MSG_LEN   (8u * 1024u * 1024u)

/* SourceDevice (flags bit 0) */
typedef enum iccoa_source_device {
    ICCOA_SRC_CAR   = 0,
    ICCOA_SRC_PHONE = 1
} iccoa_source_device_t;

/* DataFormat (flags bits 1..2) - STRICT AUDITED VALUES: RAW=0, PB3=1 */
typedef enum iccoa_data_format {
    ICCOA_FMT_RAW = 0,
    ICCOA_FMT_PB3 = 1
} iccoa_data_format_t;

/* MessageType (flags bits 3..4) */
typedef enum iccoa_msg_type {
    ICCOA_MSG_SEND      = 0,
    ICCOA_MSG_REQ       = 1,
    ICCOA_MSG_RES       = 2,
    ICCOA_MSG_SEND_SYNC = 3
} iccoa_msg_type_t;

/* CmdCategory (header byte 13) */
typedef enum iccoa_cmd_category {
    ICCOA_CAT_NONE    = 0,
    ICCOA_CAT_CONTROL = 1,
    ICCOA_CAT_SENSOR  = 2,
    ICCOA_CAT_AUTH    = 3,
    ICCOA_CAT_AUDIO   = 4,
    ICCOA_CAT_VIDEO   = 5,
    ICCOA_CAT_CERT    = 6,
    ICCOA_CAT_ACK     = 7
} iccoa_cmd_category_t;

/* AUTH methods (cat = ICCOA_CAT_AUTH = 3) */
enum {
    ICCOA_AUTH_METHOD_REQUEST  = 1,
    ICCOA_AUTH_METHOD_RESPONSE = 2,
    ICCOA_AUTH_METHOD_CONFIRM  = 3
};

/* CERT methods (cat = ICCOA_CAT_CERT = 6, port = 57249) */
enum {
    ICCOA_CERT_METHOD_CERTIFICATE = 1
};

/* CONTROL methods (cat = ICCOA_CAT_CONTROL = 1) */
enum {
    ICCOA_CTRL_HEARTBEAT                  = 1,
    ICCOA_CTRL_GET_PORT_REQ               = 2,
    ICCOA_CTRL_GET_PORT_RES               = 3,
    ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND   = 4,
    ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND   = 5,
    ICCOA_CTRL_NOTIFY_MICROPHONE_STATE    = 6,
    ICCOA_CTRL_NOTIFY_MIRROR_STATE        = 7,
    ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE  = 8,
    ICCOA_CTRL_NOTIFY_PHONE_STATE         = 9,
    ICCOA_CTRL_NOTIFY_MUSIC_INFO          = 10,
    ICCOA_CTRL_NOTIFY_NAVIGATION_INFO     = 11,
    ICCOA_CTRL_CUSTOM_KEY_EVENT           = 12,
    ICCOA_CTRL_VR_CMD_TO_PHONE            = 13,
    ICCOA_CTRL_NOTIFY_CALL_HUNG_UP        = 14,
    ICCOA_CTRL_NOTIFY_SWITCH_DAY_OR_NIGHT = 15,
    ICCOA_CTRL_AWAKEN_VOICE_ASSISTANT     = 16,
    ICCOA_CTRL_AUDIO_PLAYER_CONTROL       = 17,
    ICCOA_CTRL_NOTIFY_ADD_CAMERA          = 18,
    ICCOA_CTRL_NOTIFY_REMOVE_CAMERA       = 19,
    ICCOA_CTRL_SET_CAMERA_STATE           = 20,
    ICCOA_CTRL_CAMERA_STATE               = 21,
    ICCOA_CTRL_BLUETOOTH_MAC_INFO         = 22,
    ICCOA_CTRL_DISCONNECT                 = 23,
    ICCOA_CTRL_GET_UCAR_CONFIG_REQ        = 24,
    ICCOA_CTRL_GET_UCAR_CONFIG_RES        = 25,
    ICCOA_CTRL_GET_APP_LIST_REQ           = 26,
    ICCOA_CTRL_GET_APP_LIST_RES           = 27,
    ICCOA_CTRL_GET_APP_DETAIL_REQ         = 28,
    ICCOA_CTRL_GET_APP_DETAIL_RES         = 29,
    ICCOA_CTRL_INVOKE_APP                 = 30,
    ICCOA_CTRL_APP_STATE_CHANGED          = 31,
    ICCOA_CTRL_APP_LIST_CHANGED           = 32,
    ICCOA_CTRL_POI_ADDRESS                = 33,
    ICCOA_CTRL_CALL_INFO                  = 34,
    ICCOA_CTRL_PICK_UP_CALL               = 35
};

/* SENSOR methods (cat = ICCOA_CAT_SENSOR = 2) */
enum {
    ICCOA_SENSOR_GPS               = 1,
    ICCOA_SENSOR_LIGHTS            = 2,
    ICCOA_SENSOR_GYROSCOPE         = 3,
    ICCOA_SENSOR_ACCELERATION      = 4,
    ICCOA_SENSOR_OIL               = 5,
    ICCOA_SENSOR_GEAR_INFO         = 6,
    ICCOA_SENSOR_LIGHT_SENSOR_INFO = 7
};

/* AudioType (used as method on MEDIA 57229 cat=AUDIO and in NotifyAudioPlayerState.type) */
typedef enum iccoa_audio_type {
    ICCOA_AUDIO_UNDEFINED        = 0,
    ICCOA_AUDIO_IP_CALL          = 1,
    ICCOA_AUDIO_MODEM_CALL       = 2,
    ICCOA_AUDIO_AI_ASSISTANT     = 3,
    ICCOA_AUDIO_RING             = 4,
    ICCOA_AUDIO_NOTIFICATION     = 5,
    ICCOA_AUDIO_TTS              = 6,
    ICCOA_AUDIO_SYSTEM           = 7,
    ICCOA_AUDIO_MICROPHONE       = 9,
    ICCOA_AUDIO_NUM              = 10,
    ICCOA_AUDIO_CAST_MUSIC       = 16
} iccoa_audio_type_t;

typedef enum iccoa_audio_player_state {
    ICCOA_AUDIO_STATE_START  = 0,
    ICCOA_AUDIO_STATE_STOP   = 1,
    ICCOA_AUDIO_STATE_PAUSE  = 2,
    ICCOA_AUDIO_STATE_RESUME = 3
} iccoa_audio_player_state_t;

typedef enum iccoa_channel_mask {
    ICCOA_CH_UNKNOWN = 0,
    ICCOA_CH_MONO    = 1,
    ICCOA_CH_STEREO  = 2
} iccoa_channel_mask_t;

typedef enum iccoa_encoding_format {
    ICCOA_ENC_UNKNOWN       = 0,
    ICCOA_ENC_PCM_8BIT      = 1,
    ICCOA_ENC_PCM_16BIT     = 2,
    ICCOA_ENC_PCM_24BIT     = 3,
    ICCOA_ENC_PCM_32BIT     = 4,
    ICCOA_ENC_PCM_FLOAT     = 5
} iccoa_encoding_format_t;

typedef enum iccoa_mirror_state {
    ICCOA_MIRROR_STOP               = 0,
    ICCOA_MIRROR_DISCONNECT_LINK    = 1,
    ICCOA_MIRROR_GO_TO_DESKTOP      = 2,
    ICCOA_MIRROR_BACK_TO_FOREGROUND = 3
} iccoa_mirror_state_t;

typedef enum iccoa_call_state {
    ICCOA_CALL_UNKNOWN  = 0,
    ICCOA_CALL_IDLE     = 1,
    ICCOA_CALL_RINGING  = 2,
    ICCOA_CALL_OFFHOOK  = 3,
    ICCOA_CALL_INCOMING = 4,
    ICCOA_CALL_DIALING  = 5,
    ICCOA_CALL_ALERTING = 6,
    ICCOA_CALL_ACTIVE   = 7,
    ICCOA_CALL_HOLDING  = 8
} iccoa_call_state_t;

typedef enum iccoa_custom_keycode {
    ICCOA_KEY_UNDEFINED   = 0,
    ICCOA_KEY_MAIN        = 8103,
    ICCOA_KEY_TEL         = 8104,
    ICCOA_KEY_NAVI        = 8105,
    ICCOA_KEY_MEDIA       = 8106,
    ICCOA_KEY_VR_START    = 8107,
    ICCOA_KEY_VR_STOP     = 8108,
    ICCOA_KEY_NAVI_QUIT   = 8113,
    ICCOA_KEY_NEXT_FOCUS  = 8114,
    ICCOA_KEY_PRE_FOCUS   = 8115,
    ICCOA_KEY_IN_FOCUS    = 8116,
    ICCOA_KEY_OUT_FOCUS   = 8117,
    ICCOA_KEY_MEDIA_FAVOR = 8118
} iccoa_custom_keycode_t;

typedef enum iccoa_gear_state {
    ICCOA_GEAR_UNKNOWN = 0,
    ICCOA_GEAR_PARK    = 1,
    ICCOA_GEAR_DRIVE   = 2,
    ICCOA_GEAR_REVERSE = 3,
    ICCOA_GEAR_NEUTRAL = 4
} iccoa_gear_state_t;

typedef enum iccoa_auth_result {
    ICCOA_AUTH_RES_OK                    = 0,
    ICCOA_AUTH_RES_NEED_NORMAL_PROCEDURE = 1,
    ICCOA_AUTH_RES_NEED_USER_CONFIRM     = 2,
    ICCOA_AUTH_RES_INTERNAL_ERROR        = 3
} iccoa_auth_result_t;

typedef struct iccoa_ucar_header {
    uint32_t total_len;    /* includes 20B header */
    uint32_t seq;
    uint32_t timestamp;    /* unix seconds */
    uint8_t  source;       /* ICCOA_SRC_CAR(0) or ICCOA_SRC_PHONE(1) */
    uint8_t  data_format;  /* ICCOA_FMT_RAW(0) or ICCOA_FMT_PB3(1) */
    uint8_t  msg_type;     /* ICCOA_MSG_SEND(0)/REQ(1)/RES(2)/SEND_SYNC(3) */
    uint8_t  category;     /* ICCOA_CAT_* (1..7) */
    uint16_t method;
    uint16_t reserved;     /* normally 0 */
    uint16_t crc16;        /* populated on unpack; auto-computed on pack */
} iccoa_ucar_header_t;

int  iccoa_ucar_pack_header(uint8_t out[ICCOA_UCAR_HEADER_SIZE], const iccoa_ucar_header_t *hdr);
int  iccoa_ucar_unpack_header(const uint8_t in[ICCOA_UCAR_HEADER_SIZE], iccoa_ucar_header_t *hdr);
int  iccoa_ucar_update_header_len(uint8_t hdr_buf[ICCOA_UCAR_HEADER_SIZE], uint32_t total_len);
int  iccoa_build_ack_header(uint8_t out[ICCOA_UCAR_HEADER_SIZE], uint32_t req_seq, uint32_t timestamp_sec);
int  iccoa_ucar_build_packet(uint8_t *out, size_t out_cap, const iccoa_ucar_header_t *hdr,
                             const uint8_t *body, size_t body_len, size_t *out_len);

static inline bool iccoa_ucar_needs_ack(const iccoa_ucar_header_t *hdr) {
    return hdr != NULL && hdr->msg_type == ICCOA_MSG_SEND_SYNC;
}

/* ============================================================================
 * 3. Lightweight Bounds-Safe Protobuf3 Wire Codec
 * ============================================================================ */

enum {
    ICCOA_PB_WT_VARINT  = 0,
    ICCOA_PB_WT_FIXED64 = 1,
    ICCOA_PB_WT_LEN     = 2,
    ICCOA_PB_WT_FIXED32 = 5
};

typedef struct iccoa_pb_writer {
    uint8_t *buf;
    size_t   cap;
    size_t   pos;
    int      err;
} iccoa_pb_writer_t;

typedef struct iccoa_pb_reader {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
} iccoa_pb_reader_t;

void iccoa_pb_w_init(iccoa_pb_writer_t *w, uint8_t *buf, size_t cap);
int  iccoa_pb_w_varint(iccoa_pb_writer_t *w, uint64_t val);
int  iccoa_pb_w_tag(iccoa_pb_writer_t *w, uint32_t field_num, uint8_t wire_type);
int  iccoa_pb_w_uint32(iccoa_pb_writer_t *w, uint32_t field_num, uint32_t val);
int  iccoa_pb_w_uint32_opt(iccoa_pb_writer_t *w, uint32_t field_num, uint32_t val, bool present);
int  iccoa_pb_w_int32(iccoa_pb_writer_t *w, uint32_t field_num, int32_t val);
int  iccoa_pb_w_int32_opt(iccoa_pb_writer_t *w, uint32_t field_num, int32_t val, bool present);
int  iccoa_pb_w_uint64(iccoa_pb_writer_t *w, uint32_t field_num, uint64_t val);
int  iccoa_pb_w_int64(iccoa_pb_writer_t *w, uint32_t field_num, int64_t val);
int  iccoa_pb_w_bool(iccoa_pb_writer_t *w, uint32_t field_num, bool val);
int  iccoa_pb_w_bool_opt(iccoa_pb_writer_t *w, uint32_t field_num, bool val, bool present);
int  iccoa_pb_w_double(iccoa_pb_writer_t *w, uint32_t field_num, double val);
int  iccoa_pb_w_double_opt(iccoa_pb_writer_t *w, uint32_t field_num, double val, bool present);
int  iccoa_pb_w_float(iccoa_pb_writer_t *w, uint32_t field_num, float val);
int  iccoa_pb_w_bytes(iccoa_pb_writer_t *w, uint32_t field_num, const uint8_t *data, size_t len);
int  iccoa_pb_w_string(iccoa_pb_writer_t *w, uint32_t field_num, const char *str);
int  iccoa_pb_w_string_opt(iccoa_pb_writer_t *w, uint32_t field_num, const char *str, bool present);
int  iccoa_pb_w_submsg(iccoa_pb_writer_t *w, uint32_t field_num, const uint8_t *encoded, size_t len);

void iccoa_pb_r_init(iccoa_pb_reader_t *r, const uint8_t *data, size_t len);
static inline bool iccoa_pb_r_eof(const iccoa_pb_reader_t *r) { return !r || r->pos >= r->len; }
int  iccoa_pb_r_varint(iccoa_pb_reader_t *r, uint64_t *out);
int  iccoa_pb_r_tag(iccoa_pb_reader_t *r, uint32_t *field_num, uint8_t *wire_type);
int  iccoa_pb_r_fixed64(iccoa_pb_reader_t *r, uint64_t *out);
int  iccoa_pb_r_double(iccoa_pb_reader_t *r, double *out);
int  iccoa_pb_r_fixed32(iccoa_pb_reader_t *r, uint32_t *out);
int  iccoa_pb_r_float(iccoa_pb_reader_t *r, float *out);
int  iccoa_pb_r_bytes(iccoa_pb_reader_t *r, const uint8_t **ptr, size_t *out_len);
int  iccoa_pb_r_string_copy(iccoa_pb_reader_t *r, char *dst, size_t dst_size);
int  iccoa_pb_r_submsg(iccoa_pb_reader_t *r, iccoa_pb_reader_t *sub);
int  iccoa_pb_r_skip(iccoa_pb_reader_t *r, uint8_t wire_type);

/* ============================================================================
 * 4. ICCOA AUTH / CONTROL / SENSOR Protobuf3 Message Structs & Codecs
 * ============================================================================ */

/* --- AUTH (cat=3) --- */

typedef struct iccoa_pb_auth_request {
    int32_t  version;                    /* #1 */
    uint8_t  auth_pk[80];                /* #2 (64B raw X||Y) */
    size_t   auth_pk_len;
    uint8_t  auth_pk_hmac[64];           /* #3 (32B HMAC-SHA256) */
    size_t   auth_pk_hmac_len;
    uint8_t  agreement_pk[80];           /* #4 (64B raw X||Y) */
    size_t   agreement_pk_len;
    uint8_t  agreement_pk_sig[128];      /* #5 (DER ECDSA-SHA256) */
    size_t   agreement_pk_sig_len;
    uint8_t  random[64];                 /* #6 (32B client nonce Na) */
    size_t   random_len;
    uint8_t  id[128];                    /* #7 (phone device_id) */
    size_t   id_len;
    char     model[128];                 /* #8 */
    bool     user_confirmed;             /* #9 */
    bool     has_work_modes;
    int32_t  work_modes;                 /* #10 optional */
    bool     has_product_name;
    char     product_name[128];          /* #11 optional */
} iccoa_pb_auth_request_t;

typedef struct iccoa_pb_auth_response {
    int32_t  version;                    /* #1 (1281 = 0x0501 for v1.5) */
    uint8_t  auth_pk[80];                /* #2 */
    size_t   auth_pk_len;
    uint8_t  auth_pk_hmac[64];           /* #3 */
    size_t   auth_pk_hmac_len;
    uint8_t  agreement_pk[80];           /* #4 */
    size_t   agreement_pk_len;
    uint8_t  agreement_pk_sig[128];      /* #5 */
    size_t   agreement_pk_sig_len;
    uint8_t  random[64];                 /* #6 (32B server nonce Nb) */
    size_t   random_len;
    int32_t  result;                     /* #7 (0=OK,1=NEED_NORMAL,2=NEED_CONFIRM,3=ERR) */
    bool     has_work_modes;
    int32_t  work_modes;                 /* #8 optional (1 = NORMAL_CAST) */
    bool     has_day_or_night_mode;
    int32_t  day_or_night_mode;          /* #9 optional (1=DAY, 2=NIGHT) */
    bool     has_screen_info;
    char     screen_info[64];            /* #10 optional ("1664_736_240") */
} iccoa_pb_auth_response_t;

typedef struct iccoa_pb_auth_confirm {
    const uint8_t *cipher;               /* #1 zero-copy slice into decode buffer */
    size_t         cipher_len;
} iccoa_pb_auth_confirm_t;

int iccoa_pb_encode_auth_request(const iccoa_pb_auth_request_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_auth_request(const uint8_t *data, size_t len, iccoa_pb_auth_request_t *msg);

int iccoa_pb_encode_auth_response(const iccoa_pb_auth_response_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_auth_response(const uint8_t *data, size_t len, iccoa_pb_auth_response_t *msg);

int iccoa_pb_encode_auth_confirm(const iccoa_pb_auth_confirm_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_auth_confirm(const uint8_t *data, size_t len, iccoa_pb_auth_confirm_t *msg);

/* --- CONTROL (cat=1) --- */

typedef struct iccoa_pb_heartbeat {
    uint64_t timestamp;                  /* #1 */
} iccoa_pb_heartbeat_t;

typedef struct iccoa_pb_get_ucar_config_req {
    uint8_t reserved;                    /* empty PB3 message */
} iccoa_pb_get_ucar_config_req_t;

typedef struct iccoa_pb_get_ucar_config_res {
    uint8_t  car_br_mac[16];             /* #1 (6B) */
    size_t   car_br_mac_len;
    int32_t  screen_width;               /* #2 */
    int32_t  screen_height;              /* #3 */
    int32_t  dpi;                        /* #4 */
    int32_t  video_display_width;        /* #5 */
    int32_t  video_display_height;       /* #6 */
    int32_t  fps;                        /* #7 */
    bool     is_support_p2p;             /* #8 */
    bool     is_support_soft_ap;         /* #9 */
    bool     is_data_trans_mode;         /* #10 */
    int32_t  default_5g_channel;         /* #11 */
    bool     is_support_camera;          /* #12 */
    bool     is_support_mic;             /* #13 */
    bool     is_support_low_latency;     /* #14 */
    bool     is_support_voice_waken;     /* #15 */
    uint8_t  car_custom_field[16];       /* #16 (2B vendor_data) */
    size_t   car_custom_field_len;
    char     sdk_version[64];            /* #17 */
    bool     has_work_modes;
    int32_t  work_modes;                 /* #18 optional */
    bool     has_is_support_poi_nav;
    bool     is_support_poi_nav;         /* #19 optional */
    bool     has_is_support_rotation;
    bool     is_support_rotation;        /* #20 optional */
    bool     has_is_support_home_key;
    bool     is_support_home_key;        /* #21 optional */
    bool     has_is_support_back_key;
    bool     is_support_back_key;        /* #22 optional */
    bool     has_is_support_hevc;
    bool     is_support_hevc;            /* #23 optional (MUST be false on P2878!) */
    bool     has_real_dpi;
    int32_t  real_dpi;                   /* #24 optional */
} iccoa_pb_get_ucar_config_res_t;

typedef struct iccoa_pb_car_foreground {
    uint64_t timestamp;                  /* #1 */
} iccoa_pb_car_foreground_t;

typedef struct iccoa_pb_car_background {
    uint64_t timestamp;                  /* #1 */
} iccoa_pb_car_background_t;

typedef struct iccoa_pb_notify_mirror_state {
    int32_t mirror_state;                /* #1 iccoa_mirror_state_t */
} iccoa_pb_notify_mirror_state_t;

typedef struct iccoa_pb_notify_audio_player_state {
    int32_t type;                        /* #1 iccoa_audio_type_t */
    int32_t state;                       /* #2 iccoa_audio_player_state_t */
    int32_t sample_rate;                 /* #3 Hz (e.g. 16000, 48000) */
    int32_t channel_mask;                /* #4 iccoa_channel_mask_t */
    int32_t encoding_format;             /* #5 iccoa_encoding_format_t */
    bool    has_mime_type;
    char    mime_type[64];               /* #6 optional ("audio/raw", "audio/mp4a-latm") */
} iccoa_pb_notify_audio_player_state_t;

typedef struct iccoa_pb_notify_mic_state {
    bool    state;                       /* #1 true=start, false=stop */
    int32_t sample_rate;                 /* #2 Hz */
    int32_t channel_mask;                /* #3 iccoa_channel_mask_t */
    int32_t encoding_format;             /* #4 iccoa_encoding_format_t */
} iccoa_pb_notify_mic_state_t;

typedef struct iccoa_pb_notify_phone_state {
    int32_t cs;                          /* #1 iccoa_call_state_t */
    bool    is_screen_locked;            /* #2 */
    bool    is_wechat_qq_call;           /* #3 */
    bool    is_voice_assistant_active;   /* #4 */
    bool    has_is_low_power;
    bool    is_low_power;                /* #5 optional */
    bool    has_is_overheat;
    bool    is_overheat;                 /* #6 optional */
} iccoa_pb_notify_phone_state_t;

typedef struct iccoa_pb_call_info {
    int32_t call_state;                  /* #1 iccoa_call_state_t */
    char    number[64];                  /* #2 */
    char    name[128];                   /* #3 */
    bool    is_ip_call;                  /* #4 */
    bool    is_need_show_floating_window;/* #5 */
    int32_t connected_time;              /* #6 */
    int32_t in_call_app_id;              /* #7 */
} iccoa_pb_call_info_t;

typedef struct iccoa_pb_notify_music_info {
    char           artist_name[128];     /* #1 */
    char           album_name[128];      /* #2 */
    char           cover_art[256];       /* #3 */
    char           lyrics[512];          /* #4 */
    uint64_t       playing_times_ms;     /* #5 */
    char           title[128];           /* #6 */
    char           author_name[128];     /* #7 */
    char           writer_name[128];     /* #8 */
    char           composer_name[128];   /* #9 */
    int32_t        playing_current_time_ms; /* #10 */
    bool           is_favorite;          /* #11 */
    bool           is_playing;           /* #12 */
    bool           has_cover_art_bitmap;
    const uint8_t *cover_art_bitmap;     /* #13 optional, zero-copy slice on decode */
    size_t         cover_art_bitmap_len;
    bool           has_id;
    int32_t        id;                   /* #14 optional */
} iccoa_pb_notify_music_info_t;

typedef struct iccoa_pb_notify_nav_info {
    bool           is_navigating;        /* #1 */
    const uint8_t *direction_icon;       /* #2 zero-copy slice on decode */
    size_t         direction_icon_len;
    char           distance[64];         /* #3 */
    char           distance_unit[32];    /* #4 */
    char           operation[128];       /* #5 */
    char           where[256];           /* #6 */
    char           title1[128];          /* #7 */
    char           title2[128];          /* #8 */
    uint32_t       unknown_field_mask;   /* diagnostic bitmask of skipped fields (bit N for field N<=31) */
    uint32_t       unknown_field_count;  /* count of unknown fields skipped during decode */
} iccoa_pb_notify_nav_info_t;

typedef struct iccoa_pb_custom_key_event {
    int32_t  action;                     /* #1 */
    int32_t  keycode;                    /* #2 iccoa_custom_keycode_t */
    int32_t  meta_state;                 /* #3 */
    uint64_t timestamp;                  /* #4 */
} iccoa_pb_custom_key_event_t;

typedef struct iccoa_pb_switch_day_night {
    int32_t mode;                        /* #1 (1=DAY, 2=NIGHT) */
} iccoa_pb_switch_day_night_t;

typedef struct iccoa_pb_disconnect {
    uint8_t reserved;                    /* empty PB3 message */
} iccoa_pb_disconnect_t;

void iccoa_pb_get_ucar_config_res_from_config(iccoa_pb_get_ucar_config_res_t *res,
                                              const iccoa_config_t *cfg);

int iccoa_pb_encode_heartbeat(const iccoa_pb_heartbeat_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_heartbeat(const uint8_t *data, size_t len, iccoa_pb_heartbeat_t *msg);

int iccoa_pb_encode_get_ucar_config_req(const iccoa_pb_get_ucar_config_req_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_get_ucar_config_req(const uint8_t *data, size_t len, iccoa_pb_get_ucar_config_req_t *msg);

int iccoa_pb_encode_get_ucar_config_res(const iccoa_pb_get_ucar_config_res_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_get_ucar_config_res(const uint8_t *data, size_t len, iccoa_pb_get_ucar_config_res_t *msg);

int iccoa_pb_encode_car_foreground(const iccoa_pb_car_foreground_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_car_foreground(const uint8_t *data, size_t len, iccoa_pb_car_foreground_t *msg);

int iccoa_pb_encode_car_background(const iccoa_pb_car_background_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_car_background(const uint8_t *data, size_t len, iccoa_pb_car_background_t *msg);

int iccoa_pb_encode_notify_mirror_state(const iccoa_pb_notify_mirror_state_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_mirror_state(const uint8_t *data, size_t len, iccoa_pb_notify_mirror_state_t *msg);

int iccoa_pb_encode_notify_audio_player_state(const iccoa_pb_notify_audio_player_state_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_audio_player_state(const uint8_t *data, size_t len, iccoa_pb_notify_audio_player_state_t *msg);

int iccoa_pb_encode_notify_mic_state(const iccoa_pb_notify_mic_state_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_mic_state(const uint8_t *data, size_t len, iccoa_pb_notify_mic_state_t *msg);

int iccoa_pb_encode_notify_phone_state(const iccoa_pb_notify_phone_state_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_phone_state(const uint8_t *data, size_t len, iccoa_pb_notify_phone_state_t *msg);

int iccoa_pb_encode_call_info(const iccoa_pb_call_info_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_call_info(const uint8_t *data, size_t len, iccoa_pb_call_info_t *msg);

int iccoa_pb_encode_notify_music_info(const iccoa_pb_notify_music_info_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_music_info(const uint8_t *data, size_t len, iccoa_pb_notify_music_info_t *msg);

int iccoa_pb_encode_notify_nav_info(const iccoa_pb_notify_nav_info_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_notify_nav_info(const uint8_t *data, size_t len, iccoa_pb_notify_nav_info_t *msg);

int iccoa_pb_encode_custom_key_event(const iccoa_pb_custom_key_event_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_custom_key_event(const uint8_t *data, size_t len, iccoa_pb_custom_key_event_t *msg);

int iccoa_pb_encode_switch_day_night(const iccoa_pb_switch_day_night_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_switch_day_night(const uint8_t *data, size_t len, iccoa_pb_switch_day_night_t *msg);

int iccoa_pb_encode_disconnect(const iccoa_pb_disconnect_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_disconnect(const uint8_t *data, size_t len, iccoa_pb_disconnect_t *msg);

/* --- SENSOR (cat=2) --- */

typedef struct iccoa_pb_sensor_gps {
    double   altitude;                   /* #1 double */
    double   latitude;                   /* #2 double */
    double   longitude;                  /* #3 double */
    uint32_t antenna_state;              /* #4 uint32 */
    uint32_t pdop;                       /* #5 uint32 */
    uint32_t speed;                      /* #6 uint32 */
    uint32_t heading;                    /* #7 uint32 */
    uint32_t sats_used;                  /* #8 uint32 */
    uint32_t sats_visible;               /* #9 uint32 */
    uint64_t timestamp;                  /* #10 uint64 */
} iccoa_pb_sensor_gps_t;

typedef struct iccoa_pb_sensor_lights {
    bool low_beam_on;                    /* #1 */
    bool high_beam_on;                   /* #2 */
    bool clearance_lamp_on;              /* #3 */
    bool backup_lamp_on;                 /* #4 */
    bool stop_lamp_on;                   /* #5 */
} iccoa_pb_sensor_lights_t;

typedef struct iccoa_pb_sensor_gear_info {
    int32_t  gear;                       /* #1 iccoa_gear_state_t */
    uint32_t speed;                      /* #2 uint32 */
} iccoa_pb_sensor_gear_info_t;

typedef struct iccoa_pb_sensor_light {
    double max_lux;                      /* #1 double */
    double min_lux;                      /* #2 double */
    double current_lux;                  /* #3 double */
} iccoa_pb_sensor_light_t;

int iccoa_pb_encode_sensor_gps(const iccoa_pb_sensor_gps_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_sensor_gps(const uint8_t *data, size_t len, iccoa_pb_sensor_gps_t *msg);

int iccoa_pb_encode_sensor_lights(const iccoa_pb_sensor_lights_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_sensor_lights(const uint8_t *data, size_t len, iccoa_pb_sensor_lights_t *msg);

int iccoa_pb_encode_sensor_gear_info(const iccoa_pb_sensor_gear_info_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_sensor_gear_info(const uint8_t *data, size_t len, iccoa_pb_sensor_gear_info_t *msg);

int iccoa_pb_encode_sensor_light(const iccoa_pb_sensor_light_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_sensor_light(const uint8_t *data, size_t len, iccoa_pb_sensor_light_t *msg);

/* --- CERT (cat=6, port=57249) --- */

typedef struct iccoa_pb_car_certificate {
    const uint8_t *content;              /* #1 bytes (UTF-8 Base64 of CarVerificationData JSON) */
    size_t         content_len;
} iccoa_pb_car_certificate_t;

int iccoa_pb_encode_car_certificate(const iccoa_pb_car_certificate_t *msg, uint8_t *out, size_t cap, size_t *out_len);
int iccoa_pb_decode_car_certificate(const uint8_t *data, size_t len, iccoa_pb_car_certificate_t *msg);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_CRC_PB_H */
