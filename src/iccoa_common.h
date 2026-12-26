/**
 * @file iccoa_common.h
 * @brief Global definitions, cross-platform endian helpers, thread-safe logger,
 *        error codes, protocol constants, and configuration for touareg-iccoa.
 *
 * Target: QNX 6.6.0 ARMv7 softfp (VW Touareg CR7 MH2p P2878) & Windows host tests (C11).
 */
#ifndef ICCOA_COMMON_H
#define ICCOA_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Compiler & Utility Macros
 * ============================================================================ */

#if defined(__clang__) || defined(__GNUC__)
#define ICCOA_PRINTF_FMT(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#define ICCOA_UNUSED __attribute__((unused))
#else
#define ICCOA_PRINTF_FMT(fmt_idx, arg_idx)
#define ICCOA_UNUSED
#endif

#define ICCOA_MIN(a, b) (((a) < (b)) ? (a) : (b))
#define ICCOA_MAX(a, b) (((a) > (b)) ? (a) : (b))
#define ICCOA_ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

/* ============================================================================
 * Cross-Platform Big-Endian / Little-Endian Unaligned-Safe Helpers
 * ============================================================================ */

static inline uint16_t iccoa_rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t iccoa_rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static inline uint64_t iccoa_rd_be64(const uint8_t *p) {
    return ((uint64_t)iccoa_rd_be32(p) << 32) | (uint64_t)iccoa_rd_be32(p + 4);
}

static inline void iccoa_wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void iccoa_wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8)  & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void iccoa_wr_be64(uint8_t *p, uint64_t v) {
    iccoa_wr_be32(p, (uint32_t)(v >> 32));
    iccoa_wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline uint16_t iccoa_rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t iccoa_rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8)  |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t iccoa_rd_le64(const uint8_t *p) {
    return (uint64_t)iccoa_rd_le32(p) | ((uint64_t)iccoa_rd_le32(p + 4) << 32);
}

static inline void iccoa_wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void iccoa_wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void iccoa_wr_le64(uint8_t *p, uint64_t v) {
    iccoa_wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    iccoa_wr_le32(p + 4, (uint32_t)(v >> 32));
}

static inline double iccoa_rd_f64_le(const uint8_t *p) {
    uint64_t u = iccoa_rd_le64(p);
    double d = 0.0;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static inline void iccoa_wr_f64_le(uint8_t *p, double d) {
    uint64_t u = 0;
    memcpy(&u, &d, sizeof(u));
    iccoa_wr_le64(p, u);
}

static inline float iccoa_rd_f32_le(const uint8_t *p) {
    uint32_t u = iccoa_rd_le32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline void iccoa_wr_f32_le(uint8_t *p, float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    iccoa_wr_le32(p, u);
}

#define ICCOA_BE16_READ(p)     iccoa_rd_be16((const uint8_t *)(p))
#define ICCOA_BE32_READ(p)     iccoa_rd_be32((const uint8_t *)(p))
#define ICCOA_BE64_READ(p)     iccoa_rd_be64((const uint8_t *)(p))
#define ICCOA_BE16_WRITE(p, v) iccoa_wr_be16((uint8_t *)(p), (uint16_t)(v))
#define ICCOA_BE32_WRITE(p, v) iccoa_wr_be32((uint8_t *)(p), (uint32_t)(v))
#define ICCOA_BE64_WRITE(p, v) iccoa_wr_be64((uint8_t *)(p), (uint64_t)(v))
#define ICCOA_LE16_READ(p)     iccoa_rd_le16((const uint8_t *)(p))
#define ICCOA_LE32_READ(p)     iccoa_rd_le32((const uint8_t *)(p))
#define ICCOA_LE64_READ(p)     iccoa_rd_le64((const uint8_t *)(p))
#define ICCOA_LE16_WRITE(p, v) iccoa_wr_le16((uint8_t *)(p), (uint16_t)(v))
#define ICCOA_LE32_WRITE(p, v) iccoa_wr_le32((uint8_t *)(p), (uint32_t)(v))
#define ICCOA_LE64_WRITE(p, v) iccoa_wr_le64((uint8_t *)(p), (uint64_t)(v))

/* ============================================================================
 * Error Codes
 * ============================================================================ */

typedef enum iccoa_err {
    ICCOA_OK                    =  0,
    ICCOA_ERR_INVAL             = -1,
    ICCOA_ERR_NOMEM             = -2,
    ICCOA_ERR_OVERFLOW          = -3,
    ICCOA_ERR_CRC               = -4,
    ICCOA_ERR_PROTO             = -5,
    ICCOA_ERR_CRYPTO            = -6,
    ICCOA_ERR_AUTH_NEED_NORMAL  = -7,
    ICCOA_ERR_AUTH_NEED_CONFIRM = -8,
    ICCOA_ERR_AUTH_PIN          = -9,
    ICCOA_ERR_IO                = -10,
    ICCOA_ERR_NOT_FOUND         = -11,
    ICCOA_ERR_TIMEOUT           = -12,
    ICCOA_ERR_AGAIN             = -13,
    ICCOA_ERR_UNSUPPORTED       = -14,
    ICCOA_ERR_USB_UNPLUGGED     = -15
} iccoa_err_t;

const char *iccoa_err_str(int err);

/* ============================================================================
 * Global Protocol & P2878 Hardware Constants
 * ============================================================================ */

/* P2878 15-inch screen optimal 16-aligned 30fps parameters
 * (S26U libheycastcore hard-caps source to AVCLevel32 MaxMBPS=216,000:
 *  1664x736@30fps = 143,520 MB/s <= 216,000, 100% ITU-T H.264 compliant;
 *  CLI --fps still allows runtime override). */
#define ICCOA_DEFAULT_VIDEO_W       1664u
#define ICCOA_DEFAULT_VIDEO_H       736u
#define ICCOA_DEFAULT_DPI           240u
#define ICCOA_DEFAULT_FPS           30u
#define ICCOA_WIRED_DEFAULT_FPS     60u
#define ICCOA_WIRELESS_DEFAULT_FPS  30u
#define ICCOA_FLAG_FPS_30           "/tmp/iccoa_fps_30"
/* Non-blocking post-(AUTH+CONTROL) settling delay before activating deferred RTSP(7236)/UIBC(4321):
 * defeats S26U LA1/b.run() race where listen(7236) opens BEFORE MediaCodecList scan populates
 * VideoFormats::mCodecCapability (0xb4918 .bss zeros -> GetConfiguration() 0x0 -> M6 403). */
#define ICCOA_DEFAULT_RTSP_DELAY_MS 800u

/* Daemon release version */
#define ICCOA_DAEMON_VERSION        "2.0.14"
#define ICCOA_VERSION               ICCOA_DAEMON_VERSION
#define ICCOA_VERSION_STR           ICCOA_DAEMON_VERSION

/* Wireless pairing 6-digit numeric PIN default & optional override filename under persist_dir */
#define ICCOA_DEFAULT_WIFI_PIN      "123456"
#define ICCOA_WIFI_PIN_FILENAME     "wifi_pin.txt"

/* QNX 6.6 paths (note: /tmp is RAMFS with no mkdir/rename; persist on /mnt/persist_new) */
#define ICCOA_DEFAULT_PERSIST_DIR   "/mnt/persist_new/vw_iccoa"
#define ICCOA_DEFAULT_LOG_PATH      "/tmp/iccoa_debug.log"

/* Persist directory startup readiness retry (defeats early boot mount races) */
#define ICCOA_PERSIST_WAIT_MAX_MS   60000u
#define ICCOA_PERSIST_WAIT_STEP_MS  500u

/* Default CarLink identity values (model_id matches official ccd.data vid=0001 + pid=0001) */
#define ICCOA_DEFAULT_MODEL_ID      "00010001"
#define ICCOA_DEFAULT_SHORT_NAME    "VW Touareg"
#define ICCOA_DEFAULT_PROTO_VER     "1.5"
#define ICCOA_DEFAULT_VENDOR_DATA   "0000"
#define ICCOA_DEFAULT_SDK_VERSION   "v1.5.1-touareg-qnx"
#define ICCOA_SDK_VERSION           ICCOA_DEFAULT_SDK_VERSION

/* ICCOA protocol version codes (UCarProtocol.java / S26U 3.2.00.38) */
#define ICCOA_PROTO_VER_1_0         1
#define ICCOA_PROTO_VER_1_5         1281  /* 0x0501 = (5 << 8) | 1 */
#define ICCOA_PROTO_VER_1_7         1793  /* 0x0701 = (7 << 8) | 1 (S26U 3.2.00.38) */

/* ICCOA work mode bitmasks */
#define ICCOA_WORK_MODE_NORMAL_CAST     0x0001u
#define ICCOA_WORK_MODE_APP_FULLSCREEN  0x0004u
#define ICCOA_WORK_MODE_APP_WINDOW      0x0008u

/* Day / Night mode values (UCarProto.NotifySwitchDayOrNight.Mode) */
#define ICCOA_DAY_NIGHT_UNKNOWN     0
#define ICCOA_DAY_NIGHT_DAY         1
#define ICCOA_DAY_NIGHT_NIGHT       2

/* Logical channel ports (both wired AOA mux & wireless TCP) */
#define ICCOA_PORT_AUTH             57209
#define ICCOA_PORT_CONTROL          57219
#define ICCOA_PORT_MEDIA            57229
#define ICCOA_PORT_SENSOR           57239
#define ICCOA_PORT_CERT             57249
#define ICCOA_PORT_VIDEO_EXT        57259
#define ICCOA_PORT_RTSP             7236
#define ICCOA_PORT_RTP              15550
#define ICCOA_PORT_UIBC             4321

/* USB AOA VID/PID and identity strings */
#define ICCOA_USB_VID_SAMSUNG       0x04E8u
#define ICCOA_USB_VID_GOOGLE        0x18D1u
#define ICCOA_USB_PID_AOA           0x2D00u
#define ICCOA_USB_PID_AOA_ADB       0x2D01u
#define ICCOA_USB_PID_AOA_AUDIO     0x2D02u
#define ICCOA_USB_PID_AOA_AUDIO_ADB 0x2D03u
#define ICCOA_USB_PID_AOA_ALT1      0x2D04u
#define ICCOA_USB_PID_AOA_ALT2      0x2D05u

#define ICCOA_AOA_MANUFACTURER      "ICCOA"
#define ICCOA_AOA_MODEL             "CarLink"
#define ICCOA_AOA_DESCRIPTION       "ICCOA CarLink"
#define ICCOA_AOA_VERSION           "1.0.0"
#define ICCOA_AOA_URI               "http://www.iccoa.cn/"

/* Timing / watchdog constants */
#define ICCOA_HEARTBEAT_INTERVAL_MS       2000u
#define ICCOA_CONNECT_TIMEOUT_MS          10000u
#define ICCOA_USB_IDLE_TIMEOUT_MS         12000u
#define ICCOA_USB_PREAUTH_IDLE_TIMEOUT_MS 30000u /* Extended window before AUTH for OriginOS 6 consent popups */
#define ICCOA_BLE_HANDSHAKE_TO_MS         40000u /* > 30s S26U BLE/Wi-Fi join timeout */

/* ============================================================================
 * Global Configuration Structure
 * ============================================================================ */

typedef struct iccoa_config {
    uint8_t  car_id_bytes[6];     /* 6-byte persistent car ID */
    char     car_id[13];          /* 12 lowercase hex chars + NUL */
    char     model_id[16];        /* 8 chars, default "00000000" */
    char     short_name[32];      /* UTF-8 display name (truncated to <=16B in AOA serial) */
    char     usb_pin[16];         /* Base64(car_id_bytes[0..5]) -> 8 ASCII chars + NUL */
    char     wifi_pin[16];        /* 6-digit numeric wireless pairing PIN, default "123456" */
    char     proto_ver[16];       /* e.g. "1.5" */
    char     vendor_data[8];      /* up to 4 hex chars, default "0000" */
    char     sdk_version[64];     /* reported in GetUCarConfigResponse.sdkVersion */

    uint16_t video_w;             /* default 1664 */
    uint16_t video_h;             /* default 736 */
    uint16_t screen_w;            /* default 1664 */
    uint16_t screen_h;            /* default 736 */
    uint16_t dpi;                 /* default 240 */
    uint16_t real_dpi;            /* default 240 */
    uint8_t  fps;                 /* default 30 */
    uint8_t  day_night_mode;      /* ICCOA_DAY_NIGHT_DAY (1) or NIGHT (2) */
    uint32_t work_modes;          /* default ICCOA_WORK_MODE_NORMAL_CAST (1) */

    bool     support_hevc;        /* MUST stay false on Tegra K1 (H.264 only) */
    bool     support_mic;         /* default true */
    bool     support_low_latency; /* default true */
    bool     support_voice_waken; /* default true */
    bool     allow_direct_connect;/* default true */

    char     persist_dir[256];    /* default "/mnt/persist_new/vw_iccoa" */
    char     log_path[256];       /* default "/tmp/iccoa_debug.log" */
    int      log_level;           /* default ICCOA_LOG_INFO */
} iccoa_config_t;

void iccoa_config_init_defaults(iccoa_config_t *cfg);
void iccoa_config_set_car_id(iccoa_config_t *cfg, const uint8_t car_id_6b[6]);
bool iccoa_usb_pin_is_alnum(const char *pin);
bool iccoa_wifi_pin_is_valid(const char *pin);
bool iccoa_config_load_wifi_pin_file(iccoa_config_t *cfg, const char *path);
int  iccoa_config_format_screen_info(const iccoa_config_t *cfg, char *out, size_t out_size);
int  iccoa_config_format_aoa_serial(const iccoa_config_t *cfg, char *out, size_t out_size);

/* ============================================================================
 * Cross-Platform Clocks & Sleep
 * ============================================================================ */

uint64_t iccoa_time_ms(void);
uint32_t iccoa_time_sec(void);
uint64_t iccoa_monotonic_ms(void);
void     iccoa_sleep_ms(uint32_t ms);

/* ============================================================================
 * Startup Persist Directory Readiness Retry (up to 60s @ 500ms step)
 * ============================================================================ */

typedef bool (*iccoa_stop_check_fn)(void *user);
typedef bool (*iccoa_dir_ready_fn)(const char *dir, void *user);

bool iccoa_persist_dir_try_ready(const char *persist_dir);
int  iccoa_persist_dir_wait_ready(const char *persist_dir,
                                  uint32_t max_wait_ms,
                                  uint32_t step_ms,
                                  iccoa_stop_check_fn should_stop,
                                  iccoa_dir_ready_fn probe_fn,
                                  void *user,
                                  uint32_t *out_attempts);

/* ============================================================================
 * Thread-Safe Tiered Logger (/tmp/iccoa_debug.log + stdout)
 * ============================================================================ */

typedef enum iccoa_log_level {
    ICCOA_LOG_ERROR = 0,
    ICCOA_LOG_WARN  = 1,
    ICCOA_LOG_INFO  = 2,
    ICCOA_LOG_DEBUG = 3,
    ICCOA_LOG_TRACE = 4
} iccoa_log_level_t;

int  iccoa_log_init(const char *log_path, int min_level, bool also_stdout);
void iccoa_log_close(void);
void iccoa_log_set_level(int min_level);
int  iccoa_log_get_level(void);
void iccoa_log_write(int level, const char *tag, const char *fmt, ...) ICCOA_PRINTF_FMT(3, 4);
void iccoa_log_hexdump(int level, const char *tag, const char *label, const uint8_t *data, size_t len);

#define ICCOA_LOGE(tag, ...) iccoa_log_write(ICCOA_LOG_ERROR, (tag), __VA_ARGS__)
#define ICCOA_LOGW(tag, ...) iccoa_log_write(ICCOA_LOG_WARN,  (tag), __VA_ARGS__)
#define ICCOA_LOGI(tag, ...) iccoa_log_write(ICCOA_LOG_INFO,  (tag), __VA_ARGS__)
#define ICCOA_LOGD(tag, ...) iccoa_log_write(ICCOA_LOG_DEBUG, (tag), __VA_ARGS__)
#define ICCOA_LOGT(tag, ...) iccoa_log_write(ICCOA_LOG_TRACE, (tag), __VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_COMMON_H */
