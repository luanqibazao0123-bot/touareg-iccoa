#include "iccoa_mpegts.h"
#include "iccoa_common.h"

#include <string.h>

static const uint8_t k_h264_aud_nal[6] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x09u, 0xF0u };

static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static int64_t parse_pes_pts_90k(const uint8_t *p) {
    /* 5-byte MPEG-2 PES PTS field: [4b marker | 3b PTS[32..30] | 1b] [15b PTS[29..15] | 1b] [15b PTS[14..0] | 1b] */
    uint64_t p32_30 = (uint64_t)((p[0] >> 1) & 0x07u);
    uint64_t p29_15 = ((uint64_t)p[1] << 7) | (uint64_t)((p[2] >> 1) & 0x7Fu);
    uint64_t p14_0  = ((uint64_t)p[3] << 7) | (uint64_t)((p[4] >> 1) & 0x7Fu);
    return (int64_t)((p32_30 << 30) | (p29_15 << 15) | p14_0);
}

/* ---- Video trailing-byte AUD tracker & flush ---- */

static void vid_tail_append(iccoa_mpegts_t *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    if (len >= 6u) {
        memcpy(ctx->vid_tail, data + (len - 6u), 6u);
        ctx->vid_tail_len = 6u;
        return;
    }
    if (ctx->vid_tail_len + len <= 6u) {
        memcpy(ctx->vid_tail + ctx->vid_tail_len, data, len);
        ctx->vid_tail_len += len;
    } else {
        size_t keep = 6u - len;
        memmove(ctx->vid_tail, ctx->vid_tail + (ctx->vid_tail_len - keep), keep);
        memcpy(ctx->vid_tail + keep, data, len);
        ctx->vid_tail_len = 6u;
    }
}

static int vid_tail_has_aud(const iccoa_mpegts_t *ctx) {
    const uint8_t *t = ctx->vid_tail;
    size_t n = ctx->vid_tail_len;
    /* Check exact 5-byte tail: 00 00 00 01 09 */
    if (n >= 5u) {
        const uint8_t *p = t + (n - 5u);
        if (p[0] == 0x00u && p[1] == 0x00u && p[2] == 0x00u && p[3] == 0x01u && p[4] == 0x09u) {
            return 1;
        }
    }
    /* Check complete 6-byte AUD NAL at tail: 00 00 00 01 09 <primary_pic_type> */
    if (n >= 6u) {
        if (t[0] == 0x00u && t[1] == 0x00u && t[2] == 0x00u && t[3] == 0x01u && t[4] == 0x09u) {
            return 1;
        }
    }
    /* Check 3-byte start-code AUD at tail: 00 00 01 09 [XX] */
    if (n >= 5u) {
        const uint8_t *p = t + (n - 5u);
        if (p[0] == 0x00u && p[1] == 0x00u && p[2] == 0x01u && p[3] == 0x09u) {
            return 1;
        }
    }
    if (n >= 4u) {
        const uint8_t *p = t + (n - 4u);
        if (p[0] == 0x00u && p[1] == 0x00u && p[2] == 0x01u && p[3] == 0x09u) {
            return 1;
        }
    }
    return 0;
}

static void emit_video_bytes(iccoa_mpegts_t *ctx, const uint8_t *data, size_t len, uint64_t now_ms) {
    if (!data || len == 0) return;
    vid_tail_append(ctx, data, len);
    ctx->vid_au_dirty = 1;
    ctx->vid_saw_in_cur_rtp = 1;
    ctx->stats.video_bytes_emitted += (uint64_t)len;

    /* v1.5 P0-1 FIX: update vid_last_rx_ms AFTER on_video_bytes() completes (accounting for
     * callback duration such as 46~322ms NvMedia BeginSequence setup) so the first IDR frame
     * is NEVER falsely truncated by idle_flush immediately after RTP packet #1!
     * Adding (t_after - t_before) preserves exact synthetic now_ms in deterministic host tests
     * while advancing real-clock timestamps accurately during slow synchronous callbacks. */
    uint64_t t_before = iccoa_monotonic_ms();
    if (ctx->cfg.on_video_bytes) {
        ctx->cfg.on_video_bytes(ctx->cfg.user, data, len, ctx->vid_pts_90k);
    }
    uint64_t t_after = iccoa_monotonic_ms();
    uint64_t cb_elapsed = (t_after >= t_before) ? (t_after - t_before) : 0u;
    ctx->stats.last_video_cb_ms = cb_elapsed;
    if (cb_elapsed > ctx->stats.max_video_cb_ms) {
        ctx->stats.max_video_cb_ms = cb_elapsed;
    }
    /* Monotonic non-regressing update: if TS#1..2 in a multi-TS RTP packet stalled 150~322ms
     * in BeginSequence, subsequent fast TS#3..7 sharing the same entry now_ms MUST NOT pull
     * vid_last_rx_ms backwards and prematurely trip the 150ms idle AUD flush! */
    uint64_t base_ms = (ctx->vid_last_rx_ms > now_ms) ? ctx->vid_last_rx_ms : now_ms;
    ctx->vid_last_rx_ms = base_ms + cb_elapsed;
}

static int trigger_video_aud_flush(iccoa_mpegts_t *ctx, int from_idle) {
    if (!ctx->vid_au_dirty) return 0;
    ctx->vid_au_dirty = 0;

    if (vid_tail_has_aud(ctx)) {
        ctx->stats.aud_skipped_already_present++;
        return 0;
    }

    vid_tail_append(ctx, k_h264_aud_nal, sizeof(k_h264_aud_nal));
    if (from_idle) {
        ctx->stats.aud_flushes_idle++;
    } else {
        ctx->stats.aud_flushes_marker++;
    }

    if (ctx->cfg.on_video_flush_aud) {
        ctx->cfg.on_video_flush_aud(ctx->cfg.user, from_idle);
    } else if (ctx->cfg.on_video_bytes) {
        ctx->cfg.on_video_bytes(ctx->cfg.user, k_h264_aud_nal, sizeof(k_h264_aud_nal), ctx->vid_pts_90k);
    }
    return 1;
}

/* ---- PSI (PAT / PMT) parsing ---- */

static void parse_pat_section(iccoa_mpegts_t *ctx, const uint8_t *sec, size_t len) {
    if (len < 12u || sec[0] != 0x00u) return;
    size_t sec_len = (size_t)(((sec[1] & 0x0Fu) << 8) | sec[2]);
    if (3u + sec_len > len || sec_len < 9u) return;
    /* current_next_indicator must be 1 */
    if ((sec[5] & 0x01u) == 0u) return;

    size_t end = 3u + sec_len - 4u; /* exclude 4B CRC32 */
    ctx->stats.pat_parsed++;

    for (size_t off = 8u; off + 4u <= end; off += 4u) {
        uint16_t prog_num = rd_be16(sec + off);
        uint16_t pid = (uint16_t)(((sec[off + 2u] & 0x1Fu) << 8) | sec[off + 3u]);
        if (prog_num != 0u && pid != 0u) {
            if (ctx->stats.pmt_pid != pid) {
                ctx->stats.pmt_pid = pid;
                ctx->pmt_acc.collecting = 0;
                ctx->pmt_acc.len = 0;
            }
            break; /* Single-program WFD TS */
        }
    }
}

static void parse_pmt_section(iccoa_mpegts_t *ctx, const uint8_t *sec, size_t len) {
    if (len < 16u || sec[0] != 0x02u) return;
    size_t sec_len = (size_t)(((sec[1] & 0x0Fu) << 8) | sec[2]);
    if (3u + sec_len > len || sec_len < 13u) return;
    if ((sec[5] & 0x01u) == 0u) return;

    size_t prog_info_len = (size_t)(((sec[10] & 0x0Fu) << 8) | sec[11]);
    size_t off = 12u + prog_info_len;
    size_t end = 3u + sec_len - 4u; /* exclude 4B CRC32 */
    if (off > end) return;

    uint16_t new_vpid = ctx->stats.video_pid;
    uint8_t  new_vtype = ctx->stats.video_stream_type;
    uint16_t new_apid = ctx->stats.audio_pid;
    uint8_t  new_atype = ctx->stats.audio_stream_type;
    int found_v = 0, found_a = 0;

    while (off + 5u <= end) {
        uint8_t  stype = sec[off];
        uint16_t epid  = (uint16_t)(((sec[off + 1u] & 0x1Fu) << 8) | sec[off + 2u]);
        size_t   es_len = (size_t)(((sec[off + 3u] & 0x0Fu) << 8) | sec[off + 4u]);
        off += 5u;
        if (off + es_len > end) break;
        off += es_len;

        if (stype == ICCOA_TS_STREAM_H264 && !found_v) {
            new_vpid = epid;
            new_vtype = stype;
            found_v = 1;
        } else if (stype == ICCOA_TS_STREAM_AAC_ADTS && !found_a) {
            new_apid = epid;
            new_atype = stype;
            found_a = 1;
        } else if (stype == ICCOA_TS_STREAM_WFD_LPCM && !found_a) {
            new_apid = epid;
            new_atype = stype;
            found_a = 1;
        }
    }

    ctx->stats.pmt_parsed++;
    int changed = (!ctx->stats.pmt_locked) ||
                  (new_vpid != ctx->stats.video_pid) ||
                  (new_vtype != ctx->stats.video_stream_type) ||
                  (new_apid != ctx->stats.audio_pid) ||
                  (new_atype != ctx->stats.audio_stream_type);

    if (found_v && new_vpid != ctx->stats.video_pid) {
        ctx->vid_in_pes = 0;
        ctx->vid_pes_hdr_len = 0;
        ctx->vid_pes_hdr_need = 0;
        ctx->vid_cc_init = 0;
    }
    if (found_a && new_apid != ctx->stats.audio_pid) {
        ctx->aud_in_pes = 0;
        ctx->aud_pes_hdr_len = 0;
        ctx->aud_pes_hdr_need = 0;
        ctx->aud_buf_len = 0;
    }

    if (found_v) {
        ctx->stats.video_pid = new_vpid;
        ctx->stats.video_stream_type = new_vtype;
    }
    if (found_a) {
        ctx->stats.audio_pid = new_apid;
        ctx->stats.audio_stream_type = new_atype;
    }
    if (found_v || found_a) {
        ctx->stats.pmt_locked = 1;
        if (changed && ctx->cfg.on_pmt_update) {
            ctx->cfg.on_pmt_update(ctx->cfg.user,
                                   ctx->stats.video_pid, ctx->stats.video_stream_type,
                                   ctx->stats.audio_pid, ctx->stats.audio_stream_type);
        }
    }
}

static void feed_psi_packet(iccoa_mpegts_t *ctx, iccoa_ts_psi_acc_t *acc,
                            int is_pat, int pusi, const uint8_t *pl, size_t pl_len) {
    if (!pl || pl_len == 0) return;
    size_t pos = 0;
    if (pusi) {
        uint8_t ptr = pl[0];
        pos = 1u + (size_t)ptr;
        if (pos >= pl_len) return;
        acc->collecting = 1;
        acc->len = 0;
        acc->expected = 0;
    } else if (!acc->collecting) {
        return;
    }

    size_t take = pl_len - pos;
    if (acc->len + take > sizeof(acc->buf)) {
        take = sizeof(acc->buf) - acc->len;
    }
    memcpy(acc->buf + acc->len, pl + pos, take);
    acc->len += take;

    if (acc->expected == 0 && acc->len >= 3u) {
        size_t slen = (size_t)(((acc->buf[1] & 0x0Fu) << 8) | acc->buf[2]);
        acc->expected = 3u + slen;
        if (acc->expected > sizeof(acc->buf)) {
            acc->collecting = 0;
            acc->len = 0;
            acc->expected = 0;
            return;
        }
    }
    if (acc->expected > 0 && acc->len >= acc->expected) {
        if (is_pat) parse_pat_section(ctx, acc->buf, acc->expected);
        else        parse_pmt_section(ctx, acc->buf, acc->expected);
        acc->collecting = 0;
        acc->len = 0;
        acc->expected = 0;
    }
}

/* ---- Streaming Video PES (zero buffering!) ---- */

static void feed_video_ts_payload(iccoa_mpegts_t *ctx, int pusi,
                                  const uint8_t *pl, size_t pl_len, uint64_t now_ms) {
    if (!pl || pl_len == 0) return;
    size_t off = 0;

    if (pusi) {
        ctx->vid_pes_hdr_len = 0;
        ctx->vid_pes_hdr_need = 9u;
        ctx->vid_in_pes = 1;
        ctx->vid_pts_90k = -1;
        ctx->stats.video_pes_packets++;
    } else if (!ctx->vid_in_pes) {
        /* Stream started mid-PES before first PUSI -> still feed raw bytes so decoder can catch next SPS/IDR */
        emit_video_bytes(ctx, pl, pl_len, now_ms);
        return;
    }

    /* Consume minimal PES header (usually all in the very first PUSI=1 TS packet) */
    while (ctx->vid_pes_hdr_need > 0 && off < pl_len) {
        size_t need = ctx->vid_pes_hdr_need - ctx->vid_pes_hdr_len;
        size_t avail = pl_len - off;
        size_t cp = (avail < need) ? avail : need;
        if (ctx->vid_pes_hdr_len < sizeof(ctx->vid_pes_hdr)) {
            size_t room = sizeof(ctx->vid_pes_hdr) - ctx->vid_pes_hdr_len;
            size_t c2 = (cp < room) ? cp : room;
            memcpy(ctx->vid_pes_hdr + ctx->vid_pes_hdr_len, pl + off, c2);
        }
        ctx->vid_pes_hdr_len += cp;
        off += cp;

        if (ctx->vid_pes_hdr_len == 9u && ctx->vid_pes_hdr_need == 9u) {
            if (ctx->vid_pes_hdr[0] == 0x00u && ctx->vid_pes_hdr[1] == 0x00u &&
                ctx->vid_pes_hdr[2] == 0x01u && (ctx->vid_pes_hdr[3] >= 0xE0u && ctx->vid_pes_hdr[3] <= 0xEFu)) {
                uint8_t opt_len = ctx->vid_pes_hdr[8];
                ctx->vid_pes_hdr_need = 9u + (size_t)opt_len;
                if (opt_len == 0u) {
                    ctx->vid_pes_hdr_need = 0u;
                }
            } else {
                /* Not a PES header; treat collected bytes as raw elementary stream */
                ctx->vid_pes_hdr_need = 0u;
                emit_video_bytes(ctx, ctx->vid_pes_hdr, 9u, now_ms);
                break;
            }
        } else if (ctx->vid_pes_hdr_need > 9u && ctx->vid_pes_hdr_len >= ctx->vid_pes_hdr_need) {
            uint8_t pts_dts = (ctx->vid_pes_hdr[7] >> 6) & 0x03u;
            if ((pts_dts == 2u || pts_dts == 3u) && ctx->vid_pes_hdr_len >= 14u) {
                ctx->vid_pts_90k = parse_pes_pts_90k(ctx->vid_pes_hdr + 9u);
            }
            ctx->vid_pes_hdr_need = 0u;
            break;
        }
    }

    /* Stream remaining elementary stream bytes IMMEDIATELY without waiting for next PUSI=1 */
    if (ctx->vid_pes_hdr_need == 0u && off < pl_len) {
        emit_video_bytes(ctx, pl + off, pl_len - off, now_ms);
    }
}

/* ---- Audio PES + Strict 7-byte ADTS Single-Frame Splitter ---- */

static void drain_adts_frames(iccoa_mpegts_t *ctx) {
    size_t pos = 0;
    while (pos + 7u <= ctx->aud_buf_len) {
        const uint8_t *p = ctx->aud_buf + pos;

        /* 12-bit ADTS syncword 0xFFF + layer == 00 */
        if (p[0] != 0xFFu || (p[1] & 0xF6u) != 0xF0u) {
            pos++;
            ctx->stats.audio_adts_resyncs++;
            continue;
        }

        uint8_t protection_absent = p[1] & 0x01u;
        uint8_t sf_idx = (p[2] >> 2) & 0x0Fu;
        uint32_t frame_len = (((uint32_t)(p[3] & 0x03u)) << 11) |
                             (((uint32_t)p[4]) << 3) |
                             (((uint32_t)(p[5] >> 5)) & 0x07u);
        uint32_t min_hdr = protection_absent ? 7u : 9u;

        /* Reject impossible ADTS header values to prevent false sync lock */
        if (sf_idx > 12u || frame_len < min_hdr || frame_len > 8192u) {
            pos++;
            ctx->stats.audio_adts_resyncs++;
            continue;
        }

        /* Wait for remaining bytes of this ADTS frame if incomplete */
        if (pos + (size_t)frame_len > ctx->aud_buf_len) {
            break;
        }

        /* Deliver strictly ONE complete standalone ADTS frame per callback */
        ctx->stats.audio_adts_frames++;
        if (ctx->cfg.on_audio_adts_frame) {
            ctx->cfg.on_audio_adts_frame(ctx->cfg.user, p, (size_t)frame_len, ctx->aud_pts_90k);
        }
        pos += (size_t)frame_len;
    }

    if (pos > 0) {
        size_t rem = ctx->aud_buf_len - pos;
        if (rem > 0) {
            memmove(ctx->aud_buf, ctx->aud_buf + pos, rem);
        }
        ctx->aud_buf_len = rem;
    }
}

/* Decode WFD LPCM (stream_type=0x83, 16-bit Big-Endian PCM, optional 4B WFD 0xA0 sub-header)
 * into host-endian S16_LE frames and emit via on_audio_lpcm_pcm(). */
static void drain_lpcm_frames(iccoa_mpegts_t *ctx) {
    if (ctx->aud_lpcm_hdr_pending) {
        if (ctx->aud_buf_len < 4u) {
            return;
        }
        /* Wi-Fi Display LPCM 4-byte private sub-header (Table 5-20):
         *   [0]=0xA0 sub_stream_id, [1]=num_frame_headers, [2]=reserved,
         *   [3]=quant(bits 7..6: 0=16-bit) | sr(bits 5..3: 1=44.1k, 2=48k) | ch(bits 2..0: 0=1ch, 1=2ch) */
        uint8_t b0 = ctx->aud_buf[0];
        uint8_t b3 = ctx->aud_buf[3];
        uint8_t quant = (uint8_t)((b3 >> 6) & 0x03u);
        uint8_t sf    = (uint8_t)((b3 >> 3) & 0x07u);
        uint8_t ch_c  = (uint8_t)(b3 & 0x07u);
        if (b0 == 0xA0u && quant == 0u && (sf == 1u || sf == 2u)) {
            ctx->aud_lpcm_rate = (sf == 1u) ? 44100 : 48000;
            ctx->aud_lpcm_ch   = (ch_c == 0u) ? 1 : 2;
            size_t rem = ctx->aud_buf_len - 4u;
            if (rem > 0u) {
                memmove(ctx->aud_buf, ctx->aud_buf + 4u, rem);
            }
            ctx->aud_buf_len = rem;
        } else {
            if (ctx->aud_lpcm_rate <= 0) ctx->aud_lpcm_rate = 48000;
            if (ctx->aud_lpcm_ch != 1 && ctx->aud_lpcm_ch != 2) ctx->aud_lpcm_ch = 2;
        }
        ctx->aud_lpcm_hdr_pending = 0;
    }

    int rate = (ctx->aud_lpcm_rate > 0) ? ctx->aud_lpcm_rate : 48000;
    int ch   = (ctx->aud_lpcm_ch == 1) ? 1 : 2;
    size_t bpf = (size_t)ch * 2u;
    size_t total_frames = ctx->aud_buf_len / bpf;
    if (total_frames == 0u) {
        return;
    }

    size_t consumed_bytes = total_frames * bpf;
    if (ctx->cfg.on_audio_lpcm_pcm) {
        int16_t pcm_blk[512 * 2];
        size_t done = 0u;
        while (done < total_frames) {
            size_t chunk = total_frames - done;
            if (chunk > 512u) chunk = 512u;
            size_t samples = chunk * (size_t)ch;
            const uint8_t *src = ctx->aud_buf + done * bpf;
            for (size_t i = 0; i < samples; i++) {
                uint16_t be = (uint16_t)(((uint16_t)src[i * 2u] << 8) | (uint16_t)src[i * 2u + 1u]);
                pcm_blk[i] = (int16_t)be;
            }
            ctx->stats.audio_lpcm_frames += (uint64_t)chunk;
            ctx->cfg.on_audio_lpcm_pcm(ctx->cfg.user, rate, ch, pcm_blk, chunk, ctx->aud_pts_90k);
            done += chunk;
        }
    } else {
        ctx->stats.audio_lpcm_frames += (uint64_t)total_frames;
    }

    size_t rem = ctx->aud_buf_len - consumed_bytes;
    if (rem > 0u) {
        memmove(ctx->aud_buf, ctx->aud_buf + consumed_bytes, rem);
    }
    ctx->aud_buf_len = rem;
}

static void append_audio_es(iccoa_mpegts_t *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    if (ctx->aud_pes_bounded) {
        if (ctx->aud_pes_rem == 0) return;
        if (len > ctx->aud_pes_rem) len = ctx->aud_pes_rem;
        ctx->aud_pes_rem -= len;
    }

    while (len > 0) {
        size_t space = sizeof(ctx->aud_buf) - ctx->aud_buf_len;
        if (space == 0) {
            /* Overflow protection: try draining, otherwise drop oldest half */
            if (ctx->stats.audio_stream_type == ICCOA_TS_STREAM_WFD_LPCM) {
                drain_lpcm_frames(ctx);
            } else {
                drain_adts_frames(ctx);
            }
            space = sizeof(ctx->aud_buf) - ctx->aud_buf_len;
            if (space == 0) {
                size_t drop = ctx->aud_buf_len / 2u;
                memmove(ctx->aud_buf, ctx->aud_buf + drop, ctx->aud_buf_len - drop);
                ctx->aud_buf_len -= drop;
                space = sizeof(ctx->aud_buf) - ctx->aud_buf_len;
            }
        }
        size_t cp = (len < space) ? len : space;
        memcpy(ctx->aud_buf + ctx->aud_buf_len, data, cp);
        ctx->aud_buf_len += cp;
        data += cp;
        len -= cp;

        /* Extract complete audio frames immediately */
        if (ctx->stats.audio_stream_type == ICCOA_TS_STREAM_WFD_LPCM) {
            drain_lpcm_frames(ctx);
        } else if (ctx->stats.audio_stream_type == ICCOA_TS_STREAM_AAC_ADTS || ctx->stats.audio_stream_type == 0u) {
            drain_adts_frames(ctx);
        }
    }
}

static void feed_audio_ts_payload(iccoa_mpegts_t *ctx, int pusi,
                                  const uint8_t *pl, size_t pl_len) {
    if (!pl || pl_len == 0) return;
    size_t off = 0;

    if (pusi) {
        /* Drain any complete frames left before starting new audio PES */
        if (ctx->stats.audio_stream_type == ICCOA_TS_STREAM_WFD_LPCM) {
            drain_lpcm_frames(ctx);
            ctx->aud_lpcm_hdr_pending = 1;
        } else {
            drain_adts_frames(ctx);
        }
        ctx->aud_pes_hdr_len = 0;
        ctx->aud_pes_hdr_need = 9u;
        ctx->aud_in_pes = 1;
        ctx->aud_pes_bounded = 0;
        ctx->aud_pes_rem = 0;
        ctx->aud_pts_90k = -1;
        ctx->stats.audio_pes_packets++;
    } else if (!ctx->aud_in_pes) {
        return;
    }

    while (ctx->aud_pes_hdr_need > 0 && off < pl_len) {
        size_t need = ctx->aud_pes_hdr_need - ctx->aud_pes_hdr_len;
        size_t avail = pl_len - off;
        size_t cp = (avail < need) ? avail : need;
        if (ctx->aud_pes_hdr_len < sizeof(ctx->aud_pes_hdr)) {
            size_t room = sizeof(ctx->aud_pes_hdr) - ctx->aud_pes_hdr_len;
            size_t c2 = (cp < room) ? cp : room;
            memcpy(ctx->aud_pes_hdr + ctx->aud_pes_hdr_len, pl + off, c2);
        }
        ctx->aud_pes_hdr_len += cp;
        off += cp;

        if (ctx->aud_pes_hdr_len == 9u && ctx->aud_pes_hdr_need == 9u) {
            if (ctx->aud_pes_hdr[0] == 0x00u && ctx->aud_pes_hdr[1] == 0x00u &&
                ctx->aud_pes_hdr[2] == 0x01u &&
                ((ctx->aud_pes_hdr[3] >= 0xC0u && ctx->aud_pes_hdr[3] <= 0xDFu) ||
                 ctx->aud_pes_hdr[3] == 0xBDu)) {
                uint16_t plen = rd_be16(ctx->aud_pes_hdr + 4u);
                uint8_t opt_len = ctx->aud_pes_hdr[8];
                if (plen > 0u) {
                    size_t hdr_after_len = 3u + (size_t)opt_len;
                    ctx->aud_pes_bounded = 1;
                    ctx->aud_pes_rem = (plen > hdr_after_len) ? ((size_t)plen - hdr_after_len) : 0u;
                }
                ctx->aud_pes_hdr_need = 9u + (size_t)opt_len;
                if (opt_len == 0u) {
                    ctx->aud_pes_hdr_need = 0u;
                }
            } else {
                ctx->aud_in_pes = 0;
                ctx->aud_pes_hdr_need = 0u;
                return;
            }
        } else if (ctx->aud_pes_hdr_need > 9u && ctx->aud_pes_hdr_len >= ctx->aud_pes_hdr_need) {
            uint8_t pts_dts = (ctx->aud_pes_hdr[7] >> 6) & 0x03u;
            if ((pts_dts == 2u || pts_dts == 3u) && ctx->aud_pes_hdr_len >= 14u) {
                ctx->aud_pts_90k = parse_pes_pts_90k(ctx->aud_pes_hdr + 9u);
            }
            ctx->aud_pes_hdr_need = 0u;
            break;
        }
    }

    if (ctx->aud_pes_hdr_need == 0u && off < pl_len) {
        append_audio_es(ctx, pl + off, pl_len - off);
    }
}

/* ---- 188B TS Packet Dispatch ---- */

static void process_ts_packet(iccoa_mpegts_t *ctx, const uint8_t pkt[188], uint64_t now_ms) {
    if (pkt[0] != ICCOA_TS_SYNC_BYTE) {
        ctx->stats.ts_sync_drops++;
        return;
    }
    ctx->stats.ts_packets++;

    if (pkt[1] & 0x80u) { /* Transport Error Indicator */
        ctx->stats.ts_tei_drops++;
        return;
    }

    int pusi = (pkt[1] & 0x40u) ? 1 : 0;
    uint16_t pid = (uint16_t)(((pkt[1] & 0x1Fu) << 8) | pkt[2]);
    uint8_t afc = (pkt[3] >> 4) & 0x03u;
    uint8_t cc  = pkt[3] & 0x0Fu;

    int af_discontinuity = 0;
    if (afc == 2u || afc == 3u) {
        uint8_t af_len = pkt[4];
        if (af_len >= 1u && (pkt[5] & 0x80u)) {
            af_discontinuity = 1;
        }
    }

    if (afc == 0u || afc == 2u) {
        if (pid == ctx->stats.video_pid && af_discontinuity) {
            ctx->vid_cc_init = 0;
        }
        return; /* No payload */
    }
    size_t pos = 4u;
    if (afc == 3u) {
        uint8_t af_len = pkt[4];
        pos = 5u + (size_t)af_len;
        if (pos >= ICCOA_TS_PACKET_SIZE) {
            if (pid == ctx->stats.video_pid && af_discontinuity) {
                ctx->vid_cc_init = 0;
            }
            return;
        }
    }

    const uint8_t *pl = pkt + pos;
    size_t pl_len = ICCOA_TS_PACKET_SIZE - pos;

    if (pid == ICCOA_TS_PID_PAT) {
        feed_psi_packet(ctx, &ctx->pat_acc, 1, pusi, pl, pl_len);
    } else if (ctx->stats.pmt_pid != 0u && pid == ctx->stats.pmt_pid) {
        feed_psi_packet(ctx, &ctx->pmt_acc, 0, pusi, pl, pl_len);
    } else if (pid == ctx->stats.video_pid) {
        int cc_gap = 0;
        if (af_discontinuity) {
            ctx->vid_cc_init = 0;
        }
        if (ctx->vid_cc_init) {
            uint8_t expected_cc = (uint8_t)((ctx->vid_last_cc + 1u) & 0x0Fu);
            if (cc != expected_cc && cc != ctx->vid_last_cc) {
                ctx->stats.ts_vid_cc_gaps++;
                cc_gap = 1;
            }
        }
        ctx->vid_cc_init = 1;
        ctx->vid_last_cc = cc;
        if (cc_gap) {
            if (ctx->in_rtp_packet) {
                ctx->vid_cc_gap_in_cur_rtp = 1;
            } else {
                ctx->stats.video_loss_events++;
                if (ctx->cfg.on_video_loss) {
                    ctx->cfg.on_video_loss(ctx->cfg.user,
                                           ctx->stats.rtp_seq_gaps,
                                           ctx->stats.ts_vid_cc_gaps);
                }
            }
        }
        feed_video_ts_payload(ctx, pusi, pl, pl_len, now_ms);
    } else if (pid == ctx->stats.audio_pid) {
        feed_audio_ts_payload(ctx, pusi, pl, pl_len);
    }
}

/* ---- Public API ---- */

int iccoa_mpegts_init(iccoa_mpegts_t *ctx, const iccoa_mpegts_config_t *cfg) {
    if (!ctx) return -1;
    memset(ctx, 0, sizeof(*ctx));
    if (cfg) {
        ctx->cfg = *cfg;
    }
    if (ctx->cfg.idle_flush_ms == 0u) {
        ctx->cfg.idle_flush_ms = ICCOA_MPEGTS_DEFAULT_IDLE_MS;
    }
    ctx->stats.video_pid = ICCOA_TS_FALLBACK_VIDEO_PID;
    ctx->stats.audio_pid = ICCOA_TS_FALLBACK_AUDIO_PID;
    ctx->stats.video_stream_type = ICCOA_TS_STREAM_H264;
    ctx->stats.audio_stream_type = ICCOA_TS_STREAM_AAC_ADTS;
    ctx->vid_pts_90k = -1;
    ctx->aud_pts_90k = -1;
    return 0;
}

void iccoa_mpegts_reset(iccoa_mpegts_t *ctx) {
    if (!ctx) return;
    iccoa_mpegts_config_t saved = ctx->cfg;
    (void)iccoa_mpegts_init(ctx, &saved);
}

int iccoa_mpegts_feed_ts_bytes(iccoa_mpegts_t *ctx, const uint8_t *ts, size_t ts_len, uint64_t now_ms) {
    if (!ctx || (!ts && ts_len > 0)) return -1;
    size_t i = 0;

    while (i < ts_len) {
        if (ctx->ts_buf_len == 0u) {
            /* Fast path: aligned direct 188B packets */
            while (i + ICCOA_TS_PACKET_SIZE <= ts_len) {
                if (ts[i] == ICCOA_TS_SYNC_BYTE) {
                    process_ts_packet(ctx, ts + i, now_ms);
                    i += ICCOA_TS_PACKET_SIZE;
                } else {
                    ctx->stats.ts_sync_drops++;
                    i++;
                }
            }
            /* Skip leading non-sync bytes for remainder */
            while (i < ts_len && ts[i] != ICCOA_TS_SYNC_BYTE) {
                ctx->stats.ts_sync_drops++;
                i++;
            }
            if (i < ts_len) {
                size_t rem = ts_len - i;
                memcpy(ctx->ts_buf, ts + i, rem);
                ctx->ts_buf_len = rem;
                i = ts_len;
            }
        } else {
            size_t need = ICCOA_TS_PACKET_SIZE - ctx->ts_buf_len;
            size_t avail = ts_len - i;
            size_t cp = (avail < need) ? avail : need;
            memcpy(ctx->ts_buf + ctx->ts_buf_len, ts + i, cp);
            ctx->ts_buf_len += cp;
            i += cp;

            if (ctx->ts_buf_len == ICCOA_TS_PACKET_SIZE) {
                process_ts_packet(ctx, ctx->ts_buf, now_ms);
                ctx->ts_buf_len = 0u;
            }
        }
    }
    return 0;
}

int iccoa_mpegts_feed_rtp_packet(iccoa_mpegts_t *ctx, const uint8_t *rtp, size_t rtp_len, uint64_t now_ms) {
    if (!ctx || !rtp || rtp_len < 12u) {
        if (ctx) ctx->stats.rtp_bad_packets++;
        return -1;
    }

    uint8_t b0 = rtp[0];
    uint8_t b1 = rtp[1];
    uint8_t ver = (b0 >> 6) & 0x03u;
    if (ver != 2u) {
        ctx->stats.rtp_bad_packets++;
        return -1;
    }

    int padding    = (b0 & 0x20u) ? 1 : 0;
    int extension  = (b0 & 0x10u) ? 1 : 0;
    uint8_t csrc_n = b0 & 0x0Fu;
    uint8_t marker = (b1 & 0x80u) ? 1u : 0u;
    uint8_t pt     = b1 & 0x7Fu;
    uint16_t seq   = rd_be16(rtp + 2u);
    uint32_t ts    = rd_be32(rtp + 4u);

    size_t hdr_len = 12u + (size_t)csrc_n * 4u;
    if (hdr_len > rtp_len) {
        ctx->stats.rtp_bad_packets++;
        return -1;
    }

    if (extension) {
        if (hdr_len + 4u > rtp_len) {
            ctx->stats.rtp_bad_packets++;
            return -1;
        }
        uint16_t ext_words = rd_be16(rtp + hdr_len + 2u);
        hdr_len += 4u + (size_t)ext_words * 4u;
        if (hdr_len > rtp_len) {
            ctx->stats.rtp_bad_packets++;
            return -1;
        }
    }

    size_t payload_end = rtp_len;
    if (padding) {
        if (payload_end <= hdr_len) {
            ctx->stats.rtp_bad_packets++;
            return -1;
        }
        uint8_t pad_len = rtp[payload_end - 1u];
        if (pad_len == 0u || hdr_len + (size_t)pad_len > payload_end) {
            ctx->stats.rtp_bad_packets++;
            return -1;
        }
        payload_end -= (size_t)pad_len;
    }

    int rtp_gap_this_pkt = 0;
    if (ctx->rtp_seq_init) {
        uint16_t expected_seq = (uint16_t)(ctx->stats.last_rtp_seq + 1u);
        if (seq != expected_seq) {
            ctx->stats.rtp_seq_gaps++;
            rtp_gap_this_pkt = 1;
        }
    }
    ctx->rtp_seq_init = 1;
    ctx->stats.rtp_packets++;
    ctx->stats.last_rtp_seq = seq;
    ctx->stats.last_rtp_ts = ts;
    ctx->stats.last_rtp_pt = pt;
    ctx->stats.last_rtp_marker = marker;

    ctx->vid_saw_in_cur_rtp = 0;
    ctx->vid_cc_gap_in_cur_rtp = 0;
    ctx->in_rtp_packet = 1;
    if (payload_end > hdr_len) {
        (void)iccoa_mpegts_feed_ts_bytes(ctx, rtp + hdr_len, payload_end - hdr_len, now_ms);
    }
    ctx->in_rtp_packet = 0;

    if ((rtp_gap_this_pkt && (ctx->vid_saw_in_cur_rtp || ctx->vid_au_dirty)) ||
        ctx->vid_cc_gap_in_cur_rtp) {
        ctx->stats.video_loss_events++;
        if (ctx->cfg.on_video_loss) {
            ctx->cfg.on_video_loss(ctx->cfg.user,
                                   ctx->stats.rtp_seq_gaps,
                                   ctx->stats.ts_vid_cc_gaps);
        }
    }

    /* RTP Marker M==1 signals end of video access unit -> flush NvParser with 6B AUD if absent.
     * Guard strictly on vid_saw_in_cur_rtp so audio-only RTP packets with M=1 never prematurely
     * split an incomplete video frame! */
    if (marker && ctx->vid_saw_in_cur_rtp) {
        (void)trigger_video_aud_flush(ctx, 0);
    }
    return 0;
}

int iccoa_mpegts_feed_rtp_tcp(iccoa_mpegts_t *ctx, const uint8_t *data, size_t len, uint64_t now_ms) {
    if (!ctx || (!data && len > 0)) return -1;
    size_t pos = 0;

    while (pos < len) {
        /* Fast path when framing buffer is empty and a full [u16be len][rtp] is present */
        if (ctx->rtp_buf_len == 0u && pos + 2u <= len) {
            uint16_t pkt_len = rd_be16(data + pos);
            if (pkt_len == 0u) {
                pos += 2u;
                continue;
            }
            if (pos + 2u + (size_t)pkt_len <= len) {
                (void)iccoa_mpegts_feed_rtp_packet(ctx, data + pos + 2u, (size_t)pkt_len, now_ms);
                pos += 2u + (size_t)pkt_len;
                continue;
            }
        }

        /* Buffered path for split headers/packets */
        if (ctx->rtp_buf_len < 2u) {
            size_t need = 2u - ctx->rtp_buf_len;
            size_t avail = len - pos;
            size_t cp = (avail < need) ? avail : need;
            memcpy(ctx->rtp_buf + ctx->rtp_buf_len, data + pos, cp);
            ctx->rtp_buf_len += cp;
            pos += cp;
            if (ctx->rtp_buf_len < 2u) break;
        }

        uint16_t pkt_len = rd_be16(ctx->rtp_buf);
        if (pkt_len == 0u) {
            ctx->rtp_buf_len = 0u;
            continue;
        }

        size_t total_need = 2u + (size_t)pkt_len;
        size_t need = total_need - ctx->rtp_buf_len;
        size_t avail = len - pos;
        size_t cp = (avail < need) ? avail : need;
        memcpy(ctx->rtp_buf + ctx->rtp_buf_len, data + pos, cp);
        ctx->rtp_buf_len += cp;
        pos += cp;

        if (ctx->rtp_buf_len == total_need) {
            (void)iccoa_mpegts_feed_rtp_packet(ctx, ctx->rtp_buf + 2u, (size_t)pkt_len, now_ms);
            ctx->rtp_buf_len = 0u;
        }
    }
    return 0;
}

int iccoa_mpegts_check_idle_flush(iccoa_mpegts_t *ctx, uint64_t now_ms) {
    if (!ctx || !ctx->vid_au_dirty) return 0;
    uint32_t thr = ctx->cfg.idle_flush_ms ? ctx->cfg.idle_flush_ms : ICCOA_MPEGTS_DEFAULT_IDLE_MS;
    if (now_ms >= ctx->vid_last_rx_ms && (now_ms - ctx->vid_last_rx_ms) >= (uint64_t)thr) {
        return trigger_video_aud_flush(ctx, 1);
    }
    return 0;
}

void iccoa_mpegts_get_stats(const iccoa_mpegts_t *ctx, iccoa_mpegts_stats_t *out) {
    if (!out) return;
    if (!ctx) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = ctx->stats;
}
