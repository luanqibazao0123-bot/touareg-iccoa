#ifndef ICCOA_NVDEC_H
#define ICCOA_NVDEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra K1 NvMedia + NvParser + QNX Screen 60fps Hardware H.264 Decoder & Renderer
 * Adapted from real-car proven touareg-scrcpy sc_nvdec.c for VW Touareg CR7 (MH2p P2878).
 *
 * Verified P2878 real-car invariants preserved verbatim:
 *   - Primary mode: OEM [16, 59] Displayable "59" via screen_manage_window("How are you gentlemen?")
 *     BEFORE screen_create_window_buffers(4, 1672x748, RGBX8888).
 *   - Fallback mode: Legacy cid=37 front overlay via VWTouaregPlus :6030 /display/show.
 *   - Hardware YV12 sibling surfaces (usage=0x480, dpb+6 <= 16) + 1-slot latest-frame mailbox
 *     + dedicated async VIC render_thread (true VDE || VIC parallelism, 4Hz static keepalive).
 *   - Streaming Annex-B API for ICCOA WFD MPEG-TS:
 *       iccoa_nvdec_feed_stream() / iccoa_nvdec_feed_bytes()  (zero-buffering direct ParserParse)
 *       iccoa_nvdec_flush_aud()                               (6B H.264 AUD 00 00 00 01 09 F0)
 *   - Automatic live SPS/PPS caching for seamless error recovery (iccoa_nvdec_reinject_sps_pps).
 *   - Non-__QNX__ (Windows/Linux host test): lightweight mock & telemetry stub for full host tests.
 */

#define ICCOA_CENTER_WIN_X        240
#define ICCOA_CENTER_WIN_Y        80
#define ICCOA_CENTER_WIN_W        1672
#define ICCOA_CENTER_WIN_H        748
#define ICCOA_CID_NATIVE_CARLIFE  59
#define ICCOA_CID_LEGACY_OVERLAY  37

#define ICCOA_NVDEC_MAX_SPS_LEN   256u
#define ICCOA_NVDEC_MAX_PPS_LEN   256u

typedef enum {
    ICCOA_FILL_LETTER  = 0, /* Preserve aspect ratio, centered (fills 1:1 if within 3% AR diff) */
    ICCOA_FILL_STRETCH = 1  /* Fill canvas edge-to-edge */
} iccoa_fill_mode_t;

typedef enum {
    ICCOA_RENDER_NATIVE59 = 0, /* OEM [16, 59] CarLife transparent hole */
    ICCOA_RENDER_LEGACY37 = 1  /* Legacy cid=37 overlay via :6030 /display/show */
} iccoa_render_mode_t;

typedef struct {
    int                 win_x;       /* default 240 */
    int                 win_y;       /* default 80 */
    int                 win_w;       /* default 1672 */
    int                 win_h;       /* default 748 */
    int                 crop_bottom; /* default 0 for ICCOA CarLink */
    int                 cid;         /* 0 -> auto (59 for NATIVE59, 37 for LEGACY37) */
    int                 target_fps;  /* default 60 */
    iccoa_fill_mode_t   fill_mode;   /* default ICCOA_FILL_LETTER */
    iccoa_render_mode_t render_mode; /* default ICCOA_RENDER_NATIVE59 */
} iccoa_nvdec_config_t;

typedef struct {
    uint64_t stream_calls;
    uint64_t bytes_fed;
    uint64_t aud_flushes;
    uint64_t sps_updates;
    uint64_t pps_updates;
    uint64_t frames_decoded;
    uint64_t frames_displayed;
    uint64_t frames_dropped;
    uint64_t blit_errors;
    size_t   cached_sps_len;
    size_t   cached_pps_len;
    int      dec_w;
    int      dec_h;
    int      win_x;
    int      win_y;
    int      win_w;
    int      win_h;
    int      crop_bottom;
    int      hidden;
    int      claimed;
    int      cid;
    int      native_carlife;
    int      obs_valid;
    int      obs_vis;
    int      obs_x;
    int      obs_y;
    int      obs_w;
    int      obs_h;
} iccoa_nvdec_stats_t;

typedef struct iccoa_nvdec iccoa_nvdec_t;

/* Create / destroy decoder context (NULL cfg uses verified P2878 1672x748@60fps cid=59 defaults) */
iccoa_nvdec_t *iccoa_nvdec_create(const iccoa_nvdec_config_t *cfg);
void           iccoa_nvdec_destroy(iccoa_nvdec_t *ctx);

/* Claim / release hardware display & Tegra K1 VDE/VIC pipeline */
int  iccoa_nvdec_claim(iccoa_nvdec_t *ctx);
void iccoa_nvdec_release(iccoa_nvdec_t *ctx);
void iccoa_nvdec_emergency_restore(iccoa_nvdec_t *ctx);

/* Hot-switch between OEM [16,59] native CarLife mode and legacy cid=37 overlay */
int  iccoa_nvdec_switch_mode(iccoa_nvdec_t *ctx, int cid, iccoa_render_mode_t mode);

/* Zero-buffering streaming Annex-B H.264 feed (directly wired from iccoa_mpegts video callback).
 * Automatically extracts & caches latest SPS (NAL 7) and PPS (NAL 8) for recovery. */
int  iccoa_nvdec_feed_stream(iccoa_nvdec_t *ctx, const uint8_t *data, size_t len);

/* Alias matching audit/brief naming */
static inline int iccoa_nvdec_feed_bytes(iccoa_nvdec_t *ctx, const uint8_t *data, size_t len) {
    return iccoa_nvdec_feed_stream(ctx, data, len);
}

/* Inject standard 6-byte H.264 AUD (00 00 00 01 09 F0) to flush NvParser on frame end / idle */
int  iccoa_nvdec_flush_aud(iccoa_nvdec_t *ctx);

/* Re-inject cached SPS/PPS into NvParser (e.g. after packet loss or decoder recovery) */
int  iccoa_nvdec_reinject_sps_pps(iccoa_nvdec_t *ctx);

/* Query cached SPS/PPS bytes (returns length copied, or 0 if not yet cached) */
size_t iccoa_nvdec_get_cached_sps(const iccoa_nvdec_t *ctx, uint8_t *out, size_t cap);
size_t iccoa_nvdec_get_cached_pps(const iccoa_nvdec_t *ctx, uint8_t *out, size_t cap);

/* Periodic tick (no-op fast path when async render_thread is active) */
void iccoa_nvdec_tick(iccoa_nvdec_t *ctx);

/* Thread-safe live controls */
void iccoa_nvdec_set_hidden(iccoa_nvdec_t *ctx, int hidden);
int  iccoa_nvdec_is_hidden(const iccoa_nvdec_t *ctx);
void iccoa_nvdec_set_crop_bottom(iccoa_nvdec_t *ctx, int crop_px);
void iccoa_nvdec_set_fill_mode(iccoa_nvdec_t *ctx, iccoa_fill_mode_t fill);
void iccoa_nvdec_set_target_fps(iccoa_nvdec_t *ctx, int fps);
bool iccoa_nvdec_get_dst_rect(const iccoa_nvdec_t *ctx, int *x, int *y, int *w, int *h);
void iccoa_nvdec_get_stats(const iccoa_nvdec_t *ctx, iccoa_nvdec_stats_t *out);
void iccoa_nvdec_set_test_geometry(iccoa_nvdec_t *ctx, int dec_w, int dec_h,
                                   int dst_x, int dst_y, int dst_w, int dst_h);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_NVDEC_H */
