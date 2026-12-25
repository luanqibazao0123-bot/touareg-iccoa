#ifndef ICCOA_MPEGTS_H
#define ICCOA_MPEGTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ICCOA CarLink WFD RTP-over-TCP + Single-Program MPEG-TS Demuxer (Pure C11)
 *
 * Key real-car & audit redlines enforced:
 *   1. Framing: u16be(rtp_len) -> strip 12B(+CSRC/Ext/Pad) RTP header -> 188B 0x47 MPEG-TS
 *   2. Dynamic PAT(PID=0) -> PMT stream discovery:
 *        - stream_type 0x1B -> H.264/AVC video PID (fallback 0x1011 before PAT/PMT)
 *        - stream_type 0x0F -> ADTS AAC audio PID  (fallback 0x1100 before PAT/PMT)
 *   3. Zero-freeze streaming H.264 video PES (PES_packet_length == 0):
 *        - NEVER buffers video until the next PUSI=1 packet (eliminates +16.67ms & static freeze).
 *        - Streams stripped Annex-B video payload bytes directly to on_video_bytes() on every TS packet.
 *        - Tracks trailing bytes to detect existing H.264 AUD (00 00 00 01 09);
 *          auto-flushes with 6B AUD (00 00 00 01 09 F0) ONLY on RTP Marker M==1
 *          or caller-driven iccoa_mpegts_check_idle_flush() (default 150ms lost-tail fallback).
 *   4. Strict 7-byte ADTS audio frame splitter:
 *        - Reassembles audio PES payload and splits concatenated ADTS frames strictly by
 *          12-bit syncword 0xFFF + 13-bit aac_frame_length, delivering exactly ONE standalone
 *          ADTS frame per callback to FAAD2 (fixes multi-frame PES drop bug in legacy tc_audio.c).
 */

#define ICCOA_TS_PACKET_SIZE           188u
#define ICCOA_TS_SYNC_BYTE             0x47u
#define ICCOA_TS_PID_PAT               0x0000u
#define ICCOA_TS_FALLBACK_VIDEO_PID    0x1011u
#define ICCOA_TS_FALLBACK_AUDIO_PID    0x1100u

#define ICCOA_TS_STREAM_H264           0x1Bu
#define ICCOA_TS_STREAM_AAC_ADTS       0x0Fu
#define ICCOA_TS_STREAM_WFD_LPCM       0x83u

/* v1.5 P0-1 FIX: S26U RTPSender::queueTSPackets strictly sets RTP M==1 on AU final packet.
 * 150ms idle flush acts strictly as lost-tail fallback so slow BeginSequence (46~322ms),
 * 250KB cover-art decrypts, or large AMap P-slices are NEVER mid-slice truncated by AUD! */
#define ICCOA_MPEGTS_DEFAULT_IDLE_MS   150u
#define ICCOA_MPEGTS_IDLE_FLUSH_MS     ICCOA_MPEGTS_DEFAULT_IDLE_MS
#define ICCOA_MPEGTS_RTP_BUF_CAP       (65536u + 4u)
#define ICCOA_MPEGTS_PSI_BUF_CAP       4096u
#define ICCOA_MPEGTS_AUDIO_BUF_CAP     32768u

/* Streamed video bytes callback (called immediately per video TS packet; pts_90k may be -1 if absent) */
typedef void (*iccoa_mpegts_video_cb_t)(void *user, const uint8_t *data, size_t len, int64_t pts_90k);

/* Optional AUD flush notification callback. If NULL, demuxer feeds {00,00,00,01,09,F0} via on_video_bytes. */
typedef void (*iccoa_mpegts_aud_flush_cb_t)(void *user, int from_idle_timeout);

/* Single standalone ADTS AAC frame callback (guaranteed 1 complete ADTS frame per invocation) */
typedef void (*iccoa_mpegts_audio_adts_cb_t)(void *user, const uint8_t *adts_frame, size_t frame_len, int64_t pts_90k);

/* Optional WFD LPCM (stream_type=0x83, 16-bit BE -> LE S16 PCM) callback */
typedef void (*iccoa_mpegts_audio_lpcm_cb_t)(void *user, int sample_rate, int channels,
                                             const int16_t *pcm_s16le, size_t num_frames,
                                             int64_t pts_90k);

/* Optional PMT lock/change notification callback */
typedef void (*iccoa_mpegts_pmt_cb_t)(void *user, uint16_t video_pid, uint8_t video_type,
                                      uint16_t audio_pid, uint8_t audio_type);

/* Optional video packet loss notification callback (RTP seq gap or video TS CC jump) */
typedef void (*iccoa_mpegts_video_loss_cb_t)(void *user, uint64_t rtp_seq_gaps, uint64_t ts_vid_cc_gaps);

typedef struct {
    iccoa_mpegts_video_cb_t      on_video_bytes;
    iccoa_mpegts_aud_flush_cb_t  on_video_flush_aud;
    iccoa_mpegts_audio_adts_cb_t on_audio_adts_frame;
    iccoa_mpegts_audio_lpcm_cb_t on_audio_lpcm_pcm;
    iccoa_mpegts_pmt_cb_t        on_pmt_update;
    iccoa_mpegts_video_loss_cb_t on_video_loss;
    void                        *user;
    uint32_t                     idle_flush_ms; /* 0 -> default ICCOA_MPEGTS_DEFAULT_IDLE_MS (150ms) */
} iccoa_mpegts_config_t;

typedef struct {
    uint64_t rtp_packets;
    uint64_t rtp_bad_packets;
    uint64_t rtp_seq_gaps;
    uint64_t ts_packets;
    uint64_t ts_sync_drops;
    uint64_t ts_tei_drops;
    uint64_t ts_vid_cc_gaps;
    uint64_t video_loss_events;
    uint64_t pat_parsed;
    uint64_t pmt_parsed;
    uint64_t video_pes_packets;
    uint64_t video_bytes_emitted;
    uint64_t aud_flushes_marker;
    uint64_t aud_flushes_idle;
    uint64_t aud_skipped_already_present;
    uint64_t last_video_cb_ms;
    uint64_t max_video_cb_ms;
    uint64_t audio_pes_packets;
    uint64_t audio_adts_frames;
    uint64_t audio_adts_resyncs;
    uint64_t audio_lpcm_frames;
    uint16_t pmt_pid;
    uint16_t video_pid;
    uint16_t audio_pid;
    uint8_t  video_stream_type;
    uint8_t  audio_stream_type;
    int      pmt_locked;
    uint16_t last_rtp_seq;
    uint32_t last_rtp_ts;
    uint8_t  last_rtp_pt;
    uint8_t  last_rtp_marker;
} iccoa_mpegts_stats_t;

typedef struct {
    uint8_t  buf[ICCOA_MPEGTS_PSI_BUF_CAP];
    size_t   len;
    size_t   expected;
    int      collecting;
} iccoa_ts_psi_acc_t;

typedef struct {
    iccoa_mpegts_config_t cfg;
    iccoa_mpegts_stats_t  stats;

    /* RTP-over-TCP (u16be length prefix) framing buffer */
    uint8_t  rtp_buf[ICCOA_MPEGTS_RTP_BUF_CAP];
    size_t   rtp_buf_len;
    int      rtp_seq_init;

    /* 188B TS alignment buffer */
    uint8_t  ts_buf[ICCOA_TS_PACKET_SIZE];
    size_t   ts_buf_len;

    /* PAT / PMT PSI accumulators */
    iccoa_ts_psi_acc_t pat_acc;
    iccoa_ts_psi_acc_t pmt_acc;

    /* Streaming video PES header parser (handles split PES headers without buffering payload) */
    uint8_t  vid_pes_hdr[32];
    size_t   vid_pes_hdr_len;
    size_t   vid_pes_hdr_need;
    int      vid_in_pes;
    int64_t  vid_pts_90k;

    /* Trailing-byte AUD detector & idle flush state */
    uint8_t  vid_tail[6];
    size_t   vid_tail_len;
    int      vid_au_dirty;
    uint64_t vid_last_rx_ms;
    int      vid_saw_in_cur_rtp;
    int      vid_cc_init;
    uint8_t  vid_last_cc;
    int      in_rtp_packet;
    int      vid_cc_gap_in_cur_rtp;

    /* Audio PES header parser & ADTS frame splitter buffer */
    uint8_t  aud_pes_hdr[32];
    size_t   aud_pes_hdr_len;
    size_t   aud_pes_hdr_need;
    int      aud_in_pes;
    int      aud_pes_bounded;
    size_t   aud_pes_rem;
    int64_t  aud_pts_90k;
    int      aud_lpcm_hdr_pending;
    int      aud_lpcm_rate;
    int      aud_lpcm_ch;
    uint8_t  aud_buf[ICCOA_MPEGTS_AUDIO_BUF_CAP];
    size_t   aud_buf_len;
} iccoa_mpegts_t;

/* Initialize demuxer with callbacks and default fallback PIDs (0x1011 / 0x1100) */
int  iccoa_mpegts_init(iccoa_mpegts_t *ctx, const iccoa_mpegts_config_t *cfg);

/* Reset stream/parser state while preserving callbacks and configuration */
void iccoa_mpegts_reset(iccoa_mpegts_t *ctx);

/* Feed arbitrary TCP/AOA byte stream framed as [u16be rtp_len][rtp_packet]... */
int  iccoa_mpegts_feed_rtp_tcp(iccoa_mpegts_t *ctx, const uint8_t *data, size_t len, uint64_t now_ms);

/* Feed one complete RTP packet (without the 2-byte TCP length prefix) */
int  iccoa_mpegts_feed_rtp_packet(iccoa_mpegts_t *ctx, const uint8_t *rtp, size_t rtp_len, uint64_t now_ms);

/* Feed raw 188B MPEG-TS bytes directly (for tests or non-RTP inputs) */
int  iccoa_mpegts_feed_ts_bytes(iccoa_mpegts_t *ctx, const uint8_t *ts, size_t ts_len, uint64_t now_ms);

/* Check quiet timeout (default 150ms) and inject 6B H.264 AUD if a video AU is dirty without trailing AUD.
 * Returns 1 if an AUD flush was emitted, 0 otherwise. */
int  iccoa_mpegts_check_idle_flush(iccoa_mpegts_t *ctx, uint64_t now_ms);

/* Copy current statistics snapshot */
void iccoa_mpegts_get_stats(const iccoa_mpegts_t *ctx, iccoa_mpegts_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_MPEGTS_H */
