#ifndef ICCOA_AUDIO_H
#define ICCOA_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ICCOA CarLink Audio Subsystem for VW Touareg CR7 (MH2p P2878 / QNX 6.6)
 *
 * Features:
 *   1. FAAD2 2.11 single-frame ADTS AAC decoder for WFD embedded audio (48kHz stereo)
 *      and optional MEDIA (57229) AAC streams.
 *   2. Pure C11 48kHz stereo in-process software mixer:
 *        - Phase-continuous linear resampler (8k/16k/24k/44.1k/48k -> 48kHz) + mono->stereo upmix.
 *        - Dual bus mixing: Music (WFD / STREAM_CAST_MUSIC=16) + Overlay (TTS=6, Bixby=3,
 *          Notification=5, Ring=4, System=7, IP_Call=1).
 *        - Automatic 0.25x music ducking (64/256 Q8) whenever navigation TTS / Bixby / prompts
 *          are active, with int32 saturation clamping (zero wrap-around clipping).
 *        - Anti-drift watermark ring buffer: 60-100ms target (80ms nominal), smooth 1-sample
 *          trim above 160ms to defeat phone<->MOST crystal clock drift over long drives.
 *   3. QNX 6.6 playback via dlopen("libasound.so.2") -> /dev/snd/MPL8 (MS_ENT src=9) +
 *      VWTouaregPlus HTTP 127.0.0.1:6030/audio/focus?conn=167 & /audio/release, with strict
 *      paired stereo-media fallback {MPL8,167} -> {MPL6,156} (NEVER auto-degrades to mono ANN8/112;
 *      always resets back to MPL8/167 on new session / reacquire unless CLI or runtime override).
 *   4. Cellular HFP backoff: iccoa_audio_set_phone_call_active(ctx, true) immediately halts
 *      ALSA writes & releases DSI focus so OEM HFP + sseProc HW AEC owns the call; auto-resumes on false.
 *   5. /dev/snd/MIC6 (fallback /dev/snd/MIC3) 16kHz mono S16_LE async capture thread for Bixby /
 *      voice uplink (MEDIA 57229), automatically suppressing playback while recording.
 */

#define ICCOA_AUDIO_DEFAULT_DEV         "/dev/snd/MPL8"
#define ICCOA_AUDIO_DEFAULT_CONN        167
#define ICCOA_AUDIO_FOCUS_PORT_PRIMARY  6030
#define ICCOA_AUDIO_FOCUS_PORT_FALLBACK 6035
#define ICCOA_AUDIO_FORCE_DEV_PATH      "/tmp/iccoa_force_audio_dev"
#define ICCOA_AUDIO_USE_TEL6_FLAG_PATH  "/tmp/iccoa_use_tel6"
#define ICCOA_AUDIO_NO_SESS_HFP_PATH    "/tmp/iccoa_no_session_hfp_yield"
#define ICCOA_AUDIO_NO_ANN_HEAL_PATH    "/tmp/iccoa_no_ann_heal"
#define ICCOA_AUDIO_STUCK_ANN_CONN      112     /* CL_ANN_AMP_TTS_SDS (can wedge activeConn & mute cabin) */
#define ICCOA_AUDIO_MS_ENT_RECHECK_MS   2000u   /* Periodic MS_ENT re-probe while deferred/mismatched */
#define ICCOA_AUDIO_STUCK_ANN_HEAL_MS   15000u  /* Auto force-release stuck conn=112 after 15s block */
#define ICCOA_AUDIO_MS_ENT_ZERO_HEAL_CHECKS 3u  /* 3 consecutive ms_ent==0 checks (active==167) -> self-heal */
#define ICCOA_AUDIO_SELF_HEAL_COOLDOWN_MS 15000u
#define ICCOA_AUDIO_SELF_HEAL_MAX_TRIES 3u
#define ICCOA_AUDIO_RELEASE_COOLDOWN_MS 400u
#define ICCOA_AUDIO_TRANSIT_RETRY_MS    300u
#define ICCOA_AUDIO_TRANSIT_MAX_RETRIES 3u
#define ICCOA_AUDIO_NOT_BOUND_RETRY_MS  400u    /* Fast boot poll when DSIAudioManagement not bound yet */
#define ICCOA_AUDIO_NOT_BOUND_FB_MS     12000u  /* After 12s continuous :6030 not_bound, allow :6035 fallback */
#define ICCOA_AUDIO_ALSA_FRAGS_MAX      12      /* 240ms jitter buffer (12 x 20ms @ 960 samples/frag) */
#define ICCOA_AUDIO_IDLE_PREPARE_MS     60u     /* Natural pause threshold before silent ALSA prepare */
#define ICCOA_AUDIO_TEL_PROBE_RETRY_MS  3000u   /* Cooldown before retrying blocked TEL6/168 probe */
#define ICCOA_AUDIO_TEL_PROBE_MAX_TRIES 3u      /* Max TEL6/168 probes per HFP conflict episode */
#define ICCOA_AUDIO_MIC_DEFAULT_DEV     "/dev/snd/MIC6"
#define ICCOA_AUDIO_MIC_FALLBACK_DEV    "/dev/snd/MIC3"
#define ICCOA_AUDIO_MIC_FALLBACK2_DEV   "/dev/snd/SDS_UL"
#define ICCOA_AUDIO_MIC_DEV_OVERRIDE    "/tmp/iccoa_mic_dev"
#define ICCOA_AUDIO_NO_MIC_AES_PATH     "/tmp/iccoa_no_mic_aes"
#define ICCOA_AUDIO_MIC_AES_HOLD_MS     280u    /* Cabin echo delay + reverb tail hold */
#define ICCOA_AUDIO_MIC_AES_ECHO_Q8     10      /* ~-28 dB during pure far-end echo */
#define ICCOA_AUDIO_MIC_AES_DT_Q8       115     /* ~-7 dB during double-talk */
#define ICCOA_AUDIO_MIC_AES_QUIET_Q8    192     /* ~-2.5 dB normal call gain (avoids 30k clipping) */
#define ICCOA_AUDIO_TEL_DEV             "/dev/snd/TEL6"
#define ICCOA_AUDIO_TEL_CONN            168
#define ICCOA_AUDIO_TEL_RATE            16000u
#define ICCOA_AUDIO_TEL_CHANNELS        1u
#define ICCOA_AUDIO_TEL_RING_CAP        4096u   /* 256ms @ 16kHz mono */
#define ICCOA_AUDIO_OUT_RATE          48000u
#define ICCOA_AUDIO_OUT_CHANNELS      2u
#define ICCOA_AUDIO_MIC_RATE          16000u
#define ICCOA_AUDIO_MIC_CHANNELS      1u

/* Startup prebuffer thresholds (48kHz stereo frames; 48 frames = 1ms) */
#define ICCOA_AUDIO_PREBUF_MUSIC_FRAMES     5760u   /* 120ms smooth startup prefill for wired music (leaves 60ms cushion after 60ms burst) */
#define ICCOA_AUDIO_PREBUF_MUSIC_WAIT_MS    130u
#define ICCOA_AUDIO_PREBUF_CALL_FRAMES      2880u   /* 60ms prefill for 40ms S26U call/ring/TTS packets (prevents urun!) */
#define ICCOA_AUDIO_PREBUF_CALL_WAIT_MS     65u

/* Wireless 2.4GHz/5GHz music jitter buffer thresholds (v2.0.7: wired keeps 80/160/300ms zero-regression!) */
#define ICCOA_AUDIO_WL_PREBUF_MUSIC_FRAMES  9600u   /* 200ms wireless music startup prefill */
#define ICCOA_AUDIO_WL_PREBUF_MUSIC_WAIT_MS 240u
#define ICCOA_AUDIO_WL_BURST_MAX_FRAMES     3840u   /* <=80ms initial burst -> >=120ms ring cushion */
#define ICCOA_AUDIO_WL_TARGET_WM_FRAMES     9600u   /* 200ms wireless target watermark */
#define ICCOA_AUDIO_WL_HIGH_WM_FRAMES       15360u  /* 320ms wireless -> smooth 1-frame micro-trim */
#define ICCOA_AUDIO_WL_HARD_MAX_FRAMES      24960u  /* 520ms wireless -> snap back to 200ms target */

/* Anti-drift watermark parameters (in 48kHz stereo frames; 48 frames = 1ms)
 * v2.0.10: Widened wired music cushion (120/220/450ms) to absorb bursty OPPO/ColorOS USB AOA
 * MPEG-TS audio delivery without urun + rdrop cascades; call/overlay stays 60ms low-latency. */
#define ICCOA_AUDIO_TARGET_WM_FRAMES        5760u   /* 120ms wired target (leaves 60ms cushion after 60ms burst) */
#define ICCOA_AUDIO_HIGH_WM_FRAMES          10560u  /* 220ms wired -> smooth 1-frame micro-trim */
#define ICCOA_AUDIO_HARD_MAX_FRAMES         21600u  /* 450ms wired -> snap back to 120ms target */
#define ICCOA_AUDIO_RING_CAP_FRAMES         32768u  /* 682ms stereo ring capacity per bus */

/* Music ducking & full-duplex call gains in Q8 fixed-point (256 = 1.0x) */
#define ICCOA_AUDIO_GAIN_FULL_Q8         256
#define ICCOA_AUDIO_GAIN_CALL_OV_Q8      204     /* ~ -2 dB call voice headroom (protects AEC linearity) */
#define ICCOA_AUDIO_GAIN_CALL_RING_Q8    230     /* ~ -1 dB clear incoming ringtone during call session */
#define ICCOA_AUDIO_GAIN_CALL_PROMPT_Q8  128     /* 0.5x soft notification/prompt during active call */
#define ICCOA_AUDIO_GAIN_DUCK_Q8         64      /* 0.25x (-12 dB) during TTS / Bixby */
#define ICCOA_AUDIO_GAIN_MIC_MUTE_Q8     0       /* Mute music / non-call during half-duplex MIC capture */

/* Data-driven call routing windows (ms) & thresholds */
#define ICCOA_AUDIO_CALL_DUPLEX_HOLD_MS  500u  /* Keep full-duplex call gain active 500ms past last packet */
#define ICCOA_AUDIO_CALL_HFP_NO_PCM_MS   350u  /* Mode B: HFP active with no type=1/2 PCM within 350ms */
#define ICCOA_AUDIO_CALL_TEL_IDLE_MS     600u  /* Mode C: release TEL6/168 after 600ms without type=1/2 PCM */
#define ICCOA_AUDIO_CALL_TEL_MIN_FRAMES  3u    /* Mode C: probe TEL6/168 once >=3 type=1/2 packets arrive under HFP */

/* Data-driven 3-mode call audio route state */
typedef enum {
    ICCOA_CALL_ROUTE_NONE         = 0, /* Normal music/TTS playback */
    ICCOA_CALL_ROUTE_USB_DUPLEX   = 1, /* Mode A: USB full-duplex call on MPL8/167 + MIC6 */
    ICCOA_CALL_ROUTE_HFP_YIELD    = 2, /* Mode B: Pure BT HFP yield (pause ALSA, keep ent=167!) */
    ICCOA_CALL_ROUTE_TEL6_168     = 3, /* Mode C: /dev/snd/TEL6 (conn=168) 16kHz 1ch HW AEC speech */
    ICCOA_CALL_ROUTE_HFP_CONFLICT = 4  /* Mode C blocked: conn=104 preempted conn=168 (warned once) */
} iccoa_call_route_mode_t;

/* ICCOA AudioType stream identifiers */
typedef enum {
    ICCOA_AUDIO_STREAM_IP_CALL      = 1,
    ICCOA_AUDIO_STREAM_MODEM_CALL   = 2,
    ICCOA_AUDIO_STREAM_AI_ASSISTANT = 3,
    ICCOA_AUDIO_STREAM_RING         = 4,
    ICCOA_AUDIO_STREAM_NOTIFICATION = 5,
    ICCOA_AUDIO_STREAM_TTS          = 6,
    ICCOA_AUDIO_STREAM_SYSTEM       = 7,
    ICCOA_AUDIO_STREAM_MICROPHONE   = 9,
    ICCOA_AUDIO_STREAM_CAST_MUSIC   = 16
} iccoa_audio_stream_type_t;

typedef void (*iccoa_audio_mic_cb_t)(void *user, const uint8_t *pcm_s16le, size_t len_bytes);

typedef struct {
    const char *playback_dev;   /* NULL or "auto" -> paired with dsi_conn_id (default /dev/snd/MPL8) */
    int         dsi_conn_id;    /* <=0 -> auto paired fallback 167(MPL8)->156(MPL6) (no ANN8!) */
    const char *mic_dev;        /* NULL -> /dev/snd/MIC6 (fallback /dev/snd/MIC3) */
    int         start_worker;   /* 1 = spawn QNX ALSA worker thread, 0 = manual mixer_pull only (host tests) */
    int         mic_duck_q8;    /* 0..64 gain on playback during MIC capture (default 0 = mute) */
    const char *force_dev_path; /* NULL -> ICCOA_AUDIO_FORCE_DEV_PATH ("/tmp/iccoa_force_audio_dev") */
} iccoa_audio_config_t;

typedef struct {
    const char *dev;
    int         conn;
    int         expected_ms_ent_src; /* 9=MPL8, 3=MPL6, -1=N/A (e.g. ANN8) */
} iccoa_audio_route_pair_t;

typedef struct {
    uint64_t aac_frames_decoded;
    uint64_t aac_decode_errors;
    uint64_t music_frames_in;
    uint64_t overlay_frames_in;
    uint64_t mixed_frames_out;
    uint64_t ducked_frames;
    uint64_t clipped_samples;
    uint64_t drift_trims;
    uint64_t ring_drops;
    uint64_t pcm_bytes_written;
    uint64_t underruns;
    uint64_t write_errors;
    uint64_t gated_drops;
    uint64_t call_yield_drops;
    uint64_t tel_pcm_bytes_written;
    uint64_t call_voice_rx_pkts;
    uint64_t call_first_rx_ms;
    uint64_t call_first_nz_ms;
    int      call_first_nz_peak;
    uint64_t tel_probe_reqs;
    uint64_t tel_probe_ok;
    uint64_t tel_hfp_yield_reqs;
    uint64_t tel_hfp_yield_ok;
    uint64_t tel_hfp_restores;
    uint64_t ms_ent_heals;
    uint64_t stuck_ann_heals;
    uint64_t tel_first_wr_ms;
    uint64_t mic_bytes_captured;
    uint64_t mic_starts;
    uint64_t mic_reuses;
    int      mic_window_peak;
    size_t   music_buffered_frames;
    size_t   overlay_buffered_frames;
    size_t   voice_buffered_frames;
    size_t   ring_buffered_frames;
    size_t   prompt_buffered_frames;
    size_t   tel_buffered_samples;
    int      aac_sample_rate;
    int      aac_channels;
    int      focus_want;
    int      focus_held;
    int      focus_port;
    int      active_conn;
    int      veh_active_conn;
    int      veh_active_ent_conn;
    int      ms_ent_src;
    int      ms_ent_verify_pending;
    int      user_muted;
    int      last_peak_abs;
    int      last_tel_peak_abs;
    int      phone_call_active;
    int      call_session_active;
    int      call_route_mode;
    int      tel_focus_held;
    int      tel_hfp_yielded;
    int      session_hfp_yielded;
    int      session_hfp_armed;
    int      tel_alsa_ready;
    int      mic_active;
    int      overlay_ducking_active;
    int      wireless_mode;
    int      alsa_ready;
    uint64_t last_focus_release_ms;
    uint64_t next_focus_retry_ms;
    char     dev_name[64];
} iccoa_audio_stats_t;

/* Read-only silence telemetry snapshot for session-layer L1->L2 audio recovery watchdog */
typedef struct {
    int      focus_want;
    int      focus_held;
    int      muted;                  /* user_muted (active=8) || software mute || volume == 0 */
    int      phone_call_active;
    int      mic_active;
    int      overlay_active;         /* overlay_hint_mask != 0 || overlay_bus.used > 0 */
    int      active_conn;
    int      recent_peak;            /* most recent music PCM peak abs (0..32767) */
    uint64_t music_aac_rx_count;     /* WFD / CAST_MUSIC ADTS frames received & decoded */
    uint64_t music_frames_in;        /* total music frames pushed (ADTS + PCM) */
    uint64_t music_non_zero_frames;  /* count of music pushes with peak > 0 */
    uint64_t music_non_zero_ms;      /* monotonic ms of last non-zero music frame (0 if never) */
    uint64_t last_music_rx_ms;       /* monotonic ms of last music push */
    uint32_t wd_l2_consecutive;      /* cross-session consecutive L2 recovery count */
    uint64_t wd_last_l2_ms;          /* monotonic ms of last L2 recovery trigger */
    char     dev_name[64];
} iccoa_audio_silence_telemetry_t;

/* Parsed :6030/audio/focus HTTP response (v1.6 P0-1 + v1.8 P1-1 is_paused detection) */
typedef struct {
    bool ok_confirmed;   /* standard OK: ... err=0 ... confirmed!=false */
    bool is_transient;   /* http==200 && !not_bound && err==0 && confirmed==false */
    bool is_paused;      /* ev=pauseConn OR (active_conn > 0 && active_conn != target_conn) */
    bool not_bound;      /* resp contains "not bound" */
    bool user_muted;     /* active==8 (MUTE_USER) */
    bool late_confirmed; /* late arrival recognized (e.g. active==167 || ent==167 with err==0) */
    int  err_code;       /* parsed err=N (-1 if absent) */
    int  active_conn;    /* parsed active=N (-1 if absent) */
    int  ent_conn;       /* parsed ent=N (-1 if absent) */
    int  confirmed_conn; /* effective acquired conn (>0) or -1 */
} iccoa_audio_focus_resp_info_t;

/* Optional injectable focus HTTP/clock/sleep & AHUB MS_ENT hooks (for deterministic host unit tests) */
typedef int      (*iccoa_audio_http_get_fn)(void *user, int port, const char *path,
                                            char *out_body, size_t body_cap, int timeout_ms);
typedef uint64_t (*iccoa_audio_now_ms_fn)(void *user);
typedef void     (*iccoa_audio_sleep_ms_fn)(void *user, uint32_t ms);
typedef int      (*iccoa_audio_read_ms_ent_fn)(void *user, int *out_src, int *out_dst);

typedef struct {
    iccoa_audio_http_get_fn http_get;
    iccoa_audio_now_ms_fn   now_ms;
    iccoa_audio_sleep_ms_fn sleep_ms;
    void                   *user;
} iccoa_audio_focus_hooks_t;

typedef struct iccoa_audio iccoa_audio_t;

/* Lifecycle */
iccoa_audio_t *iccoa_audio_create(const iccoa_audio_config_t *cfg);
void           iccoa_audio_destroy(iccoa_audio_t *ctx);

/* Decode one standalone ADTS AAC frame (from iccoa_mpegts) and push to Music bus (48kHz stereo).
 * Returns decoded output frames (>0) on success, 0 if init-only, <0 on decode error. */
int  iccoa_audio_feed_wfd_adts(iccoa_audio_t *ctx, const uint8_t *adts_frame, size_t len);

/* Push raw S16_LE PCM from MEDIA (57229) for any ICCOA AudioType (auto-routes to Music vs Overlay bus,
 * auto-resamples 8k/16k/24k/44.1k/48k -> 48kHz, mono -> stereo). */
int  iccoa_audio_push_media_pcm(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type,
                                int sample_rate, int channels,
                                const int16_t *pcm, size_t num_frames);

/* Push ADTS AAC frame from MEDIA (57229) for a specific ICCOA AudioType (e.g. TTS/Notification/Music) */
int  iccoa_audio_push_media_adts(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type,
                                 const uint8_t *adts_frame, size_t len);

/* Notify explicit stream start/stop from CONTROL NotifyAudioPlayerState(8) (optional hint for ducking hold) */
void iccoa_audio_set_stream_state(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type, bool playing);

/* Pull num_frames of mixed 48kHz stereo S16_LE PCM (out must hold num_frames * 2 int16_t).
 * Applies 0.25x ducking, int32 saturation limiting, anti-drift >160ms 1-frame micro-trim, and HFP/MIC mute.
 * Returns number of frames written (always num_frames, zero-padded on silence/underrun). */
size_t iccoa_audio_mixer_pull(iccoa_audio_t *ctx, int16_t *out_stereo, size_t num_frames);

/* Compute ALSA playback pull frame count without zero-padding underruns:
 * returns 960 when avail >= 960; when 0 < avail < 960 returns 0 if !timed_out (wait for next packet),
 * or avail if timed_out (drain tail frames without zero-padding to 960). */
size_t iccoa_audio_calc_pull_frames(size_t avail, bool timed_out);

/* Compute startup prebuffer frame target: 80ms (3840 frames) for wired music, 60ms (2880) for call/ring/TTS. */
size_t   iccoa_audio_calc_prebuf_frames(bool is_call_or_overlay);
size_t   iccoa_audio_calc_prebuf_frames_mode(bool is_call_or_overlay, bool wireless);
uint32_t iccoa_audio_calc_prebuf_wait_ms(bool is_call_or_overlay, bool wireless);

/* Compute safe first-burst pull frames on ALSA start/resume without draining packets to zero. */
size_t   iccoa_audio_calc_burst_frames(size_t avail, bool is_low_lat);
size_t   iccoa_audio_calc_burst_frames_mode(size_t avail, bool is_low_lat, bool wireless);

/* v2.0.7: Toggle wireless jitter buffer profile (200ms/320ms/520ms); wired (false) keeps 80/160/300ms! */
void     iccoa_audio_set_wireless_mode(iccoa_audio_t *ctx, bool wireless);
bool     iccoa_audio_is_wireless_mode(const iccoa_audio_t *ctx);

/* v2.0.7: Pure predicate deciding whether ALSA underrun/EPIPE recovery must force need_prebuf re-arm. */
bool     iccoa_audio_should_reprebuf_on_underrun(bool alsa_is_underrun, int write_errno);

/* Pull downmixed 16kHz 1ch S16_LE speech samples from TEL6 buffer (returns samples pulled). */
size_t iccoa_audio_tel_pull(iccoa_audio_t *ctx, int16_t *out_mono, size_t max_samples);

/* Flush audio rings & reset FAAD2 decoder state */
void iccoa_audio_flush(iccoa_audio_t *ctx);

/* QNX DSI focus control (:6030/audio/focus?conn=167 & /audio/release, :6035 fallback) */
void iccoa_audio_focus_begin(iccoa_audio_t *ctx);
void iccoa_audio_focus_end(iccoa_audio_t *ctx);
void iccoa_audio_focus_reacquire(iccoa_audio_t *ctx, int cur_active_ent_conn);
void iccoa_audio_reset_primary_route(iccoa_audio_t *ctx);
int  iccoa_audio_get_active_conn(const iccoa_audio_t *ctx);
void iccoa_audio_release_sync(iccoa_audio_t *ctx);

/* Data-driven call routing & live vehicle DSI state sync (v1.8 P0/P1):
 *   - iccoa_audio_is_hfp_conn(conn): true for {103, 104, 106}
 *   - iccoa_audio_set_user_muted(ctx, muted): real-time MUTE_USER (activeConn==8) sync for L2 watchdog
 *   - iccoa_audio_on_vehicle_active_conn(ctx, conn): syncs user_muted, Mode A/B/C routing & MS_ENT refresh
 *   - iccoa_audio_on_call_ended(ctx): immediate hangup-edge TEL6/168 release (built-in :6035 only) & duplex exit
 *   - iccoa_audio_tick(ctx, now_ms): evaluates Mode B/C timers (350ms HFP / 600ms TEL6 idle release) */
bool iccoa_audio_is_hfp_conn(int conn);
void iccoa_audio_set_user_muted(iccoa_audio_t *ctx, bool muted);
void iccoa_audio_on_vehicle_active_conn(iccoa_audio_t *ctx, int active_conn);
void iccoa_audio_on_vehicle_audio_state(iccoa_audio_t *ctx, int active_conn, int active_ent_conn);
void iccoa_audio_set_call_session_active(iccoa_audio_t *ctx, bool active);
void iccoa_audio_on_call_connected(iccoa_audio_t *ctx);
void iccoa_audio_on_call_ended(iccoa_audio_t *ctx);
void iccoa_audio_session_hfp_yield(iccoa_audio_t *ctx);
void iccoa_audio_session_hfp_restore(iccoa_audio_t *ctx);
void iccoa_audio_set_use_tel6(iccoa_audio_t *ctx, bool enable);
void iccoa_audio_tick(iccoa_audio_t *ctx, uint64_t now_ms);

/* Direct HFP yield control (pauses ALSA & clears music_bus WITHOUT releasing ent=167!) */
void iccoa_audio_set_phone_call_active(iccoa_audio_t *ctx, bool active);
bool iccoa_audio_is_phone_call_active(const iccoa_audio_t *ctx);

/* /dev/snd/MIC3 async capture (16kHz mono S16_LE); automatically suppresses MPL6 to prevent feedback */
int  iccoa_audio_mic_start(iccoa_audio_t *ctx, int sample_rate, int channels,
                           iccoa_audio_mic_cb_t on_mic_pcm, void *user);
void iccoa_audio_mic_stop(iccoa_audio_t *ctx);
bool iccoa_audio_is_mic_active(const iccoa_audio_t *ctx);

/* v2.0.15 Mode A software Acoustic Echo Suppressor (AES) + soft limiter (Q8 fixed-point).
 * Returns applied gain in Q8 (10..256). */
int  iccoa_audio_apply_mic_aes(int16_t *samples, size_t n_samples,
                               int far_ref_peak, int *io_gain_q8);

/* Master volume (0..100) & mute */
void iccoa_audio_set_volume(iccoa_audio_t *ctx, int vol_0_100);
void iccoa_audio_set_mute(iccoa_audio_t *ctx, bool mute);

void iccoa_audio_get_stats(iccoa_audio_t *ctx, iccoa_audio_stats_t *out);
void iccoa_audio_get_silence_telemetry(iccoa_audio_t *ctx, iccoa_audio_silence_telemetry_t *out);
void iccoa_audio_clear_recent_peak(iccoa_audio_t *ctx);
void iccoa_audio_wd_record_l2(iccoa_audio_t *ctx, uint64_t now_ms);
void iccoa_audio_wd_reset_l2_failures(iccoa_audio_t *ctx);

/* Strict paired stereo media fallback route table: {MPL8,167,9} -> {MPL6,156,3} (NO ANN8!) */
const iccoa_audio_route_pair_t *iccoa_audio_get_fallback_routes(size_t *out_count);
const char *iccoa_audio_dev_for_conn(int dsi_conn_id);
int         iccoa_audio_conn_for_dev(const char *dev_name);

/* Parse :6030/audio/focus HTTP response; sets *out_user_muted=true when active=8 (MUTE_USER). */
int  iccoa_audio_check_focus_resp(int http_code, const char *resp, bool *out_user_muted);
void iccoa_audio_parse_focus_resp(int http_code, const char *resp, int req_conn,
                                  iccoa_audio_focus_resp_info_t *out);

/* Host unit-test helpers for deterministic DSI focus / cooldown / TEL6 / MS_ENT / watchdog verification */
void iccoa_audio_set_focus_hooks(iccoa_audio_t *ctx, const iccoa_audio_focus_hooks_t *hooks);
void iccoa_audio_set_ms_ent_hook(iccoa_audio_t *ctx, iccoa_audio_read_ms_ent_fn fn, void *user);
void iccoa_audio_drive_focus_begin_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_focus_end_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_tel_probe_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_tel_release_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_session_hfp_yield_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_hfp_restore_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_ms_ent_refresh_sync(iccoa_audio_t *ctx);
void iccoa_audio_drive_self_heal_sync(iccoa_audio_t *ctx);
void iccoa_audio_set_no_ann_heal_path(iccoa_audio_t *ctx, const char *path);
void iccoa_audio_set_test_focus_state(iccoa_audio_t *ctx, int focus_held, int user_muted);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_AUDIO_H */
