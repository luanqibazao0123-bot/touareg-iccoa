/**
 * @file iccoa_aeabi.c
 * @brief Platform runtime for touareg-iccoa:
 *        - QNX 6.6 ARMv7 softfp __aeabi_memcpy/memmove/memset/memclr shims
 *        - mbedtls_hardware_poll() (/dev/urandom on QNX/POSIX, rand_s() on Windows)
 *        - Thread-safe tiered logger (/tmp/iccoa_debug.log + stdout)
 *        - Monotonic/wall clocks, error strings, and iccoa_config_t helpers
 */

#ifdef _WIN32
#define _CRT_RAND_S
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "iccoa_common.h"

/* ============================================================================
 * 1. QNX 6.6 ARMv7 softfp EABI Memory Shims
 * ============================================================================ */

#if defined(__QNX__) || defined(__QNXNTO__)

#define ICCOA_EABI __attribute__((visibility("hidden"), used))

static void *(*volatile iccoa_mc_)(void *, const void *, size_t) = memcpy;
static void *(*volatile iccoa_mm_)(void *, const void *, size_t) = memmove;
static void *(*volatile iccoa_ms_)(void *, int, size_t) = memset;

ICCOA_EABI void __aeabi_memcpy(void *d, const void *s, size_t n)  { iccoa_mc_(d, s, n); }
ICCOA_EABI void __aeabi_memcpy4(void *d, const void *s, size_t n) { iccoa_mc_(d, s, n); }
ICCOA_EABI void __aeabi_memcpy8(void *d, const void *s, size_t n) { iccoa_mc_(d, s, n); }
ICCOA_EABI void __aeabi_memmove(void *d, const void *s, size_t n)  { iccoa_mm_(d, s, n); }
ICCOA_EABI void __aeabi_memmove4(void *d, const void *s, size_t n) { iccoa_mm_(d, s, n); }
ICCOA_EABI void __aeabi_memmove8(void *d, const void *s, size_t n) { iccoa_mm_(d, s, n); }
/* Note: ARM EABI swaps (size, value) arguments compared to standard memset(d, c, n) */
ICCOA_EABI void __aeabi_memset(void *d, size_t n, int c)  { iccoa_ms_(d, c, n); }
ICCOA_EABI void __aeabi_memset4(void *d, size_t n, int c) { iccoa_ms_(d, c, n); }
ICCOA_EABI void __aeabi_memset8(void *d, size_t n, int c) { iccoa_ms_(d, c, n); }
ICCOA_EABI void __aeabi_memclr(void *d, size_t n)  { iccoa_ms_(d, 0, n); }
ICCOA_EABI void __aeabi_memclr4(void *d, size_t n) { iccoa_ms_(d, 0, n); }
ICCOA_EABI void __aeabi_memclr8(void *d, size_t n) { iccoa_ms_(d, 0, n); }

#endif /* __QNX__ || __QNXNTO__ */

/* ============================================================================
 * 2. mbedTLS Hardware Entropy Callback (MBEDTLS_ENTROPY_HARDWARE_ALT)
 * ============================================================================ */

#define ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED (-0x003C)

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen);

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    if (!olen || (!output && len > 0)) {
        return ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    *olen = 0;
    if (len == 0) {
        return 0;
    }

#if defined(_WIN32)
    size_t pos = 0;
    while (pos < len) {
        unsigned int r = 0;
        if (rand_s(&r) != 0) {
            return ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        size_t chunk = ICCOA_MIN(sizeof(r), len - pos);
        memcpy(output + pos, &r, chunk);
        pos += chunk;
    }
    *olen = pos;
    return 0;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, output + got, len - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        if (r == 0) {
            close(fd);
            return ICCOA_MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        got += (size_t)r;
    }
    close(fd);
    *olen = got;
    return 0;
#endif
}

/* ============================================================================
 * 3. Error Strings
 * ============================================================================ */

const char *iccoa_err_str(int err) {
    switch (err) {
        case ICCOA_OK:                    return "OK";
        case ICCOA_ERR_INVAL:             return "INVAL";
        case ICCOA_ERR_NOMEM:             return "NOMEM";
        case ICCOA_ERR_OVERFLOW:          return "OVERFLOW";
        case ICCOA_ERR_CRC:               return "CRC_MISMATCH";
        case ICCOA_ERR_PROTO:             return "PROTO_ERROR";
        case ICCOA_ERR_CRYPTO:            return "CRYPTO_ERROR";
        case ICCOA_ERR_AUTH_NEED_NORMAL:  return "AUTH_NEED_NORMAL";
        case ICCOA_ERR_AUTH_NEED_CONFIRM: return "AUTH_NEED_CONFIRM";
        case ICCOA_ERR_AUTH_PIN:          return "AUTH_PIN_FAILED";
        case ICCOA_ERR_IO:                return "IO_ERROR";
        case ICCOA_ERR_NOT_FOUND:         return "NOT_FOUND";
        case ICCOA_ERR_TIMEOUT:           return "TIMEOUT";
        case ICCOA_ERR_AGAIN:             return "AGAIN";
        case ICCOA_ERR_UNSUPPORTED:       return "UNSUPPORTED";
        case ICCOA_ERR_USB_UNPLUGGED:     return "USB_UNPLUGGED";
        default:                          return "UNKNOWN";
    }
}

/* ============================================================================
 * 4. Cross-Platform Clocks & Sleep
 * ============================================================================ */

uint64_t iccoa_time_ms(void) {
#if defined(_WIN32)
    FILETIME ft;
    ULARGE_INTEGER uli;
    GetSystemTimeAsFileTime(&ft);
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    /* FILETIME epoch 1601-01-01 to Unix epoch 1970-01-01 = 116444736000000000 * 100ns */
    if (uli.QuadPart < 116444736000000000ULL) {
        return 0;
    }
    return (uli.QuadPart - 116444736000000000ULL) / 10000ULL;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

uint32_t iccoa_time_sec(void) {
    return (uint32_t)(iccoa_time_ms() / 1000ULL);
}

uint64_t iccoa_monotonic_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return iccoa_time_ms();
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

void iccoa_sleep_ms(uint32_t ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
    }
#endif
}

/* ============================================================================
 * 4b. Startup Persist Directory Readiness Retry (up to 60s @ 500ms step)
 * ============================================================================ */

bool iccoa_persist_dir_try_ready(const char *persist_dir) {
    if (!persist_dir || persist_dir[0] == '\0') {
        return false;
    }
    char dir[300];
    size_t len = strlen(persist_dir);
    if (len >= sizeof(dir)) {
        return false;
    }
    memcpy(dir, persist_dir, len + 1u);
    while (len > 1u && (dir[len - 1u] == '/' || dir[len - 1u] == '\\')) {
        dir[--len] = '\0';
    }

#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(dir);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (!CreateDirectoryA(dir, NULL)) {
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                return false;
            }
        }
        attr = GetFileAttributesA(dir);
    }
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    char probe[340];
    int n = snprintf(probe, sizeof(probe), "%s\\.iccoa_rw_probe", dir);
    if (n <= 0 || (size_t)n >= sizeof(probe)) {
        return false;
    }
    HANDLE h = CreateFileA(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    (void)DeleteFileA(probe);
    return true;
#else
    struct stat st;
    if (stat(dir, &st) != 0) {
        if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
            return false;
        }
        if (stat(dir, &st) != 0) {
            return false;
        }
    }
    if (!S_ISDIR(st.st_mode)) {
        return false;
    }
    if (access(dir, W_OK | X_OK) != 0) {
        return false;
    }
    char probe[340];
    int n = snprintf(probe, sizeof(probe), "%s/.iccoa_rw_probe", dir);
    if (n <= 0 || (size_t)n >= sizeof(probe)) {
        return false;
    }
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return false;
    }
    close(fd);
    (void)unlink(probe);
    return true;
#endif
}

int iccoa_persist_dir_wait_ready(const char *persist_dir,
                                 uint32_t max_wait_ms,
                                 uint32_t step_ms,
                                 iccoa_stop_check_fn should_stop,
                                 iccoa_dir_ready_fn probe_fn,
                                 void *user,
                                 uint32_t *out_attempts) {
    if (!persist_dir || persist_dir[0] == '\0') {
        if (out_attempts) *out_attempts = 0u;
        return ICCOA_ERR_INVAL;
    }
    uint32_t eff_step = (step_ms > 0u) ? step_ms : ICCOA_PERSIST_WAIT_STEP_MS;
    uint64_t start_ms = iccoa_monotonic_ms();
    uint64_t deadline = start_ms + (uint64_t)max_wait_ms;
    uint32_t attempts = 0u;

    for (;;) {
        if (should_stop && should_stop(user)) {
            if (out_attempts) *out_attempts = attempts;
            return ICCOA_ERR_AGAIN;
        }
        attempts++;
        bool ready = probe_fn ? probe_fn(persist_dir, user)
                              : iccoa_persist_dir_try_ready(persist_dir);
        if (ready) {
            if (out_attempts) *out_attempts = attempts;
            return ICCOA_OK;
        }
        uint64_t now = iccoa_monotonic_ms();
        if (max_wait_ms == 0u || now >= deadline) {
            if (out_attempts) *out_attempts = attempts;
            return ICCOA_ERR_TIMEOUT;
        }
        if (attempts == 1u || (attempts % 10u) == 0u) {
            ICCOA_LOGW("PERSIST", "Waiting for persist_dir '%s' to become writable (attempt=%u, elapsed=%llu/%u ms)...",
                       persist_dir, (unsigned)attempts,
                       (unsigned long long)(now - start_ms), (unsigned)max_wait_ms);
        }
        uint64_t rem = deadline - now;
        uint32_t sleep_target = (rem < (uint64_t)eff_step) ? (uint32_t)rem : eff_step;
        uint32_t slept = 0u;
        while (slept < sleep_target) {
            if (should_stop && should_stop(user)) {
                if (out_attempts) *out_attempts = attempts;
                return ICCOA_ERR_AGAIN;
            }
            uint32_t chunk = sleep_target - slept;
            if (should_stop && chunk > 100u) {
                chunk = 100u;
            }
            iccoa_sleep_ms(chunk);
            slept += chunk;
        }
    }
}

/* ============================================================================
 * 5. Global Config Helpers (Base64 USB PIN + UTF-8 Truncation + AOA Serial)
 * ============================================================================ */

static void iccoa_b64_encode_6b(const uint8_t in[6], char out[9]) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 2; i++) {
        uint32_t v = ((uint32_t)in[i * 3] << 16) |
                     ((uint32_t)in[i * 3 + 1] << 8) |
                     (uint32_t)in[i * 3 + 2];
        out[i * 4 + 0] = tbl[(v >> 18) & 0x3Fu];
        out[i * 4 + 1] = tbl[(v >> 12) & 0x3Fu];
        out[i * 4 + 2] = tbl[(v >> 6)  & 0x3Fu];
        out[i * 4 + 3] = tbl[v & 0x3Fu];
    }
    out[8] = '\0';
}

void iccoa_config_set_car_id(iccoa_config_t *cfg, const uint8_t car_id_6b[6]) {
    static const char hex[] = "0123456789abcdef";
    if (!cfg || !car_id_6b) {
        return;
    }
    memcpy(cfg->car_id_bytes, car_id_6b, 6);
    for (int i = 0; i < 6; i++) {
        cfg->car_id[i * 2]     = hex[(car_id_6b[i] >> 4) & 0x0Fu];
        cfg->car_id[i * 2 + 1] = hex[car_id_6b[i] & 0x0Fu];
    }
    cfg->car_id[12] = '\0';
    iccoa_b64_encode_6b(car_id_6b, cfg->usb_pin);
}

bool iccoa_usb_pin_is_alnum(const char *pin) {
    if (!pin || pin[0] == '\0') {
        return false;
    }
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)pin; *p != '\0'; p++) {
        if (!((*p >= '0' && *p <= '9') ||
              (*p >= 'A' && *p <= 'Z') ||
              (*p >= 'a' && *p <= 'z'))) {
            return false;
        }
        n++;
    }
    return n >= 6u;
}

bool iccoa_wifi_pin_is_valid(const char *pin) {
    if (!pin) {
        return false;
    }
    for (size_t i = 0; i < 6u; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            return false;
        }
    }
    return pin[6] == '\0';
}

bool iccoa_config_load_wifi_pin_file(iccoa_config_t *cfg, const char *path) {
    if (!cfg) {
        return false;
    }
    snprintf(cfg->wifi_pin, sizeof(cfg->wifi_pin), "%s", ICCOA_DEFAULT_WIFI_PIN);
    if (!path || path[0] == '\0') {
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }
    char raw[128];
    size_t got = fread(raw, 1, sizeof(raw) - 1u, fp);
    fclose(fp);
    raw[got] = '\0';

    /* Skip optional UTF-8 BOM */
    char *s = raw;
    if (got >= 3u && (unsigned char)s[0] == 0xEFu &&
        (unsigned char)s[1] == 0xBBu && (unsigned char)s[2] == 0xBFu) {
        s += 3;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t' ||
                        s[len - 1u] == '\r' || s[len - 1u] == '\n')) {
        s[--len] = '\0';
    }
    if (iccoa_wifi_pin_is_valid(s)) {
        snprintf(cfg->wifi_pin, sizeof(cfg->wifi_pin), "%s", s);
        return true;
    }
    ICCOA_LOGW("CONFIG", "Invalid wireless PIN in '%s' (must be 6 ASCII digits) -> falling back to default %s",
               path, ICCOA_DEFAULT_WIFI_PIN);
    return false;
}

void iccoa_config_init_defaults(iccoa_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    static const uint8_t default_id[6] = { 0x56, 0x57, 0x32, 0x38, 0x37, 0x38 }; /* "VW2878" */
    iccoa_config_set_car_id(cfg, default_id);
    snprintf(cfg->wifi_pin, sizeof(cfg->wifi_pin), "%s", ICCOA_DEFAULT_WIFI_PIN);

    snprintf(cfg->model_id, sizeof(cfg->model_id), "%s", ICCOA_DEFAULT_MODEL_ID);
    snprintf(cfg->short_name, sizeof(cfg->short_name), "%s", ICCOA_DEFAULT_SHORT_NAME);
    snprintf(cfg->proto_ver, sizeof(cfg->proto_ver), "%s", ICCOA_DEFAULT_PROTO_VER);
    snprintf(cfg->vendor_data, sizeof(cfg->vendor_data), "%s", ICCOA_DEFAULT_VENDOR_DATA);
    snprintf(cfg->sdk_version, sizeof(cfg->sdk_version), "%s", ICCOA_DEFAULT_SDK_VERSION);

    cfg->video_w             = ICCOA_DEFAULT_VIDEO_W;
    cfg->video_h             = ICCOA_DEFAULT_VIDEO_H;
    cfg->screen_w            = ICCOA_DEFAULT_VIDEO_W;
    cfg->screen_h            = ICCOA_DEFAULT_VIDEO_H;
    cfg->dpi                 = ICCOA_DEFAULT_DPI;
    cfg->real_dpi            = ICCOA_DEFAULT_DPI;
    cfg->fps                 = ICCOA_DEFAULT_FPS;
    cfg->day_night_mode      = ICCOA_DAY_NIGHT_DAY;
    cfg->work_modes          = ICCOA_WORK_MODE_NORMAL_CAST;

    cfg->support_hevc        = false; /* Tegra K1 NVDEC is H.264 only */
    cfg->support_mic         = true;
    cfg->support_low_latency = true;
    cfg->support_voice_waken = true;
    cfg->allow_direct_connect = true;

    snprintf(cfg->persist_dir, sizeof(cfg->persist_dir), "%s", ICCOA_DEFAULT_PERSIST_DIR);
    snprintf(cfg->log_path, sizeof(cfg->log_path), "%s", ICCOA_DEFAULT_LOG_PATH);
    cfg->log_level           = ICCOA_LOG_INFO;
}

int iccoa_config_format_screen_info(const iccoa_config_t *cfg, char *out, size_t out_size) {
    if (!cfg || !out || out_size == 0) {
        return ICCOA_ERR_INVAL;
    }
    int n = snprintf(out, out_size, "%u_%u_%u",
                     (unsigned)cfg->video_w,
                     (unsigned)cfg->video_h,
                     (unsigned)cfg->dpi);
    if (n < 0 || (size_t)n >= out_size) {
        return ICCOA_ERR_OVERFLOW;
    }
    return n;
}

/* Truncate UTF-8 string to <= max_bytes on codepoint boundary; append "..." (U+2026) if truncated */
static void iccoa_truncate_utf8(const char *src, char *dst, size_t max_bytes) {
    size_t slen = strlen(src);
    if (slen <= max_bytes) {
        memcpy(dst, src, slen + 1);
        return;
    }
    /* U+2026 HORIZONTAL ELLIPSIS is 3 UTF-8 bytes: E2 80 A6 */
    if (max_bytes < 3) {
        dst[0] = '\0';
        return;
    }
    size_t limit = max_bytes - 3;
    size_t cut = 0;
    size_t i = 0;
    while (i < slen) {
        uint8_t b = (uint8_t)src[i];
        size_t clen = 1;
        if ((b & 0x80u) == 0) {
            clen = 1;
        } else if ((b & 0xE0u) == 0xC0u) {
            clen = 2;
        } else if ((b & 0xF0u) == 0xE0u) {
            clen = 3;
        } else if ((b & 0xF8u) == 0xF0u) {
            clen = 4;
        }
        if (i + clen > limit || i + clen > slen) {
            break;
        }
        i += clen;
        cut = i;
    }
    memcpy(dst, src, cut);
    dst[cut + 0] = (char)0xE2;
    dst[cut + 1] = (char)0x80;
    dst[cut + 2] = (char)0xA6;
    dst[cut + 3] = '\0';
}

int iccoa_config_format_aoa_serial(const iccoa_config_t *cfg, char *out, size_t out_size) {
    if (!cfg || !out || out_size == 0) {
        return ICCOA_ERR_INVAL;
    }
    char short_trunc[20];
    iccoa_truncate_utf8(cfg->short_name, short_trunc, 16);
    int n = snprintf(out, out_size, "%.12s;%.8s;%s;%.12s;%s;%.4s",
                     cfg->car_id,
                     cfg->model_id,
                     short_trunc,
                     cfg->usb_pin,
                     cfg->proto_ver,
                     cfg->vendor_data);
    if (n < 0 || (size_t)n >= out_size) {
        return ICCOA_ERR_OVERFLOW;
    }
    return n;
}

/* ============================================================================
 * 6. Thread-Safe Tiered Logger (/tmp/iccoa_debug.log + stdout)
 * ============================================================================ */

#define ICCOA_LOG_MAX_FILE_BYTES (2u * 1024u * 1024u)

static FILE  *g_log_fp          = NULL;
static char   g_log_path[256]   = { 0 };
static int    g_log_level       = ICCOA_LOG_INFO;
static bool   g_log_stdout      = true;
static size_t g_log_file_bytes  = 0;

#if defined(_WIN32)
static INIT_ONCE        g_log_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_log_cs;

static BOOL CALLBACK iccoa_log_init_cs(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_log_cs);
    return TRUE;
}

static void iccoa_log_lock(void) {
    InitOnceExecuteOnce(&g_log_once, iccoa_log_init_cs, NULL, NULL);
    EnterCriticalSection(&g_log_cs);
}

static void iccoa_log_unlock(void) {
    LeaveCriticalSection(&g_log_cs);
}
#else
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void iccoa_log_lock(void) {
    pthread_mutex_lock(&g_log_mu);
}

static void iccoa_log_unlock(void) {
    pthread_mutex_unlock(&g_log_mu);
}
#endif

static const char *iccoa_level_name(int level) {
    switch (level) {
        case ICCOA_LOG_ERROR: return "ERR";
        case ICCOA_LOG_WARN:  return "WRN";
        case ICCOA_LOG_INFO:  return "INF";
        case ICCOA_LOG_DEBUG: return "DBG";
        case ICCOA_LOG_TRACE: return "TRC";
        default:              return "UNK";
    }
}

int iccoa_log_init(const char *log_path, int min_level, bool also_stdout) {
    iccoa_log_lock();
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    g_log_level      = min_level;
    g_log_stdout     = also_stdout;
    g_log_file_bytes = 0;
    g_log_path[0]    = '\0';

    if (log_path && log_path[0] != '\0') {
        snprintf(g_log_path, sizeof(g_log_path), "%s", log_path);
        g_log_fp = fopen(g_log_path, "ab");
        if (g_log_fp) {
#ifndef _WIN32
            (void)chmod(g_log_path, 0644);
#endif
            if (fseek(g_log_fp, 0, SEEK_END) == 0) {
                long pos = ftell(g_log_fp);
                if (pos > 0) {
                    g_log_file_bytes = (size_t)pos;
                }
            }
        }
    }
    int rc = (log_path && log_path[0] != '\0' && !g_log_fp) ? ICCOA_ERR_IO : ICCOA_OK;
    iccoa_log_unlock();
    return rc;
}

void iccoa_log_close(void) {
    iccoa_log_lock();
    if (g_log_fp) {
        fflush(g_log_fp);
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    g_log_file_bytes = 0;
    iccoa_log_unlock();
}

void iccoa_log_set_level(int min_level) {
    iccoa_log_lock();
    g_log_level = min_level;
    iccoa_log_unlock();
}

int iccoa_log_get_level(void) {
    iccoa_log_lock();
    int lvl = g_log_level;
    iccoa_log_unlock();
    return lvl;
}

static void iccoa_format_timestamp(char out[32]) {
    uint64_t ms = iccoa_time_ms();
    time_t sec = (time_t)(ms / 1000ULL);
    unsigned rem_ms = (unsigned)(ms % 1000ULL);
    struct tm tm_buf;
#if defined(_WIN32)
    localtime_s(&tm_buf, &sec);
#else
    localtime_r(&sec, &tm_buf);
#endif
    snprintf(out, 32, "%04d-%02d-%02d %02d:%02d:%02d.%03u",
             tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, rem_ms);
}

void iccoa_log_write(int level, const char *tag, const char *fmt, ...) {
    if (!fmt) {
        return;
    }
    /* Fast check without locking (benign race on scalar int) */
    if (level > g_log_level) {
        return;
    }

    char ts[32];
    iccoa_format_timestamp(ts);

    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char line[1152];
    int n = snprintf(line, sizeof(line), "[%s] [%s] [%s] %s\n",
                     ts, iccoa_level_name(level), tag ? tag : "ICCOA", msg);
    if (n <= 0) {
        return;
    }
    size_t write_len = (size_t)n;
    if (write_len >= sizeof(line)) {
        write_len = sizeof(line) - 1;
        line[write_len - 1] = '\n';
    }

    iccoa_log_lock();
    if (level <= g_log_level) {
        if (g_log_stdout) {
            fwrite(line, 1, write_len, stdout);
            fflush(stdout);
        }
        if (g_log_fp) {
            /* In-place truncate on cap: QNX /tmp RAMFS forbids rename() and mkdir() */
            if (g_log_file_bytes + write_len > ICCOA_LOG_MAX_FILE_BYTES && g_log_path[0] != '\0') {
                fclose(g_log_fp);
                g_log_fp = fopen(g_log_path, "wb");
#ifndef _WIN32
                if (g_log_fp) {
                    (void)chmod(g_log_path, 0644);
                }
#endif
                g_log_file_bytes = 0;
            }
            if (g_log_fp) {
                size_t wr = fwrite(line, 1, write_len, g_log_fp);
                g_log_file_bytes += wr;
                fflush(g_log_fp);
            }
        }
    }
    iccoa_log_unlock();
}

void iccoa_log_hexdump(int level, const char *tag, const char *label,
                       const uint8_t *data, size_t len) {
    if (level > g_log_level || (!data && len > 0)) {
        return;
    }
    size_t dump_len = ICCOA_MIN(len, 64u);
    char hexbuf[64 * 3 + 16];
    size_t pos = 0;
    for (size_t i = 0; i < dump_len; i++) {
        int n = snprintf(hexbuf + pos, sizeof(hexbuf) - pos, "%02X%s",
                         data[i], (i + 1 < dump_len) ? " " : "");
        if (n <= 0) break;
        pos += (size_t)n;
    }
    if (len > dump_len) {
        snprintf(hexbuf + pos, sizeof(hexbuf) - pos, " ...");
    } else if (dump_len == 0) {
        snprintf(hexbuf, sizeof(hexbuf), "(empty)");
    }
    iccoa_log_write(level, tag, "%s (%zu B): %s", label ? label : "hex", len, hexbuf);
}
