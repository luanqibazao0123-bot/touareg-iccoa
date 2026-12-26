/**
 * @file iccoa_crc_pb.c
 * @brief CRC-16/ARC, UCar 20B header & ACK builder, Protobuf3 wire codec,
 *        and ICCOA AUTH / CONTROL / SENSOR message encoders & decoders.
 */

#include "iccoa_crc_pb.h"

#include <string.h>

/* ============================================================================
 * 1. CRC-16/ARC (init=0x0000, reflected poly=0xA001)
 *    Exact match with com.ucar.protocol.Crc16.CRC16_TABLE
 * ============================================================================ */

static const uint16_t k_crc16_arc_table[256] = {
    0x0000u, 0xC0C1u, 0xC181u, 0x0140u, 0xC301u, 0x03C0u, 0x0280u, 0xC241u,
    0xC601u, 0x06C0u, 0x0780u, 0xC741u, 0x0500u, 0xC5C1u, 0xC481u, 0x0440u,
    0xCC01u, 0x0CC0u, 0x0D80u, 0xCD41u, 0x0F00u, 0xCFC1u, 0xCE81u, 0x0E40u,
    0x0A00u, 0xCAC1u, 0xCB81u, 0x0B40u, 0xC901u, 0x09C0u, 0x0880u, 0xC841u,
    0xD801u, 0x18C0u, 0x1980u, 0xD941u, 0x1B00u, 0xDBC1u, 0xDA81u, 0x1A40u,
    0x1E00u, 0xDEC1u, 0xDF81u, 0x1F40u, 0xDD01u, 0x1DC0u, 0x1C80u, 0xDC41u,
    0x1400u, 0xD4C1u, 0xD581u, 0x1540u, 0xD701u, 0x17C0u, 0x1680u, 0xD641u,
    0xD201u, 0x12C0u, 0x1380u, 0xD341u, 0x1100u, 0xD1C1u, 0xD081u, 0x1040u,
    0xF001u, 0x30C0u, 0x3180u, 0xF141u, 0x3300u, 0xF3C1u, 0xF281u, 0x3240u,
    0x3600u, 0xF6C1u, 0xF781u, 0x3740u, 0xF501u, 0x35C0u, 0x3480u, 0xF441u,
    0x3C00u, 0xFCC1u, 0xFD81u, 0x3D40u, 0xFF01u, 0x3FC0u, 0x3E80u, 0xFE41u,
    0xFA01u, 0x3AC0u, 0x3B80u, 0xFB41u, 0x3900u, 0xF9C1u, 0xF881u, 0x3840u,
    0x2800u, 0xE8C1u, 0xE981u, 0x2940u, 0xEB01u, 0x2BC0u, 0x2A80u, 0xEA41u,
    0xEE01u, 0x2EC0u, 0x2F80u, 0xEF41u, 0x2D00u, 0xEDC1u, 0xEC81u, 0x2C40u,
    0xE401u, 0x24C0u, 0x2580u, 0xE541u, 0x2700u, 0xE7C1u, 0xE681u, 0x2640u,
    0x2200u, 0xE2C1u, 0xE381u, 0x2340u, 0xE101u, 0x21C0u, 0x2080u, 0xE041u,
    0xA001u, 0x60C0u, 0x6180u, 0xA141u, 0x6300u, 0xA3C1u, 0xA281u, 0x6240u,
    0x6600u, 0xA6C1u, 0xA781u, 0x6740u, 0xA501u, 0x65C0u, 0x6480u, 0xA441u,
    0x6C00u, 0xACC1u, 0xAD81u, 0x6D40u, 0xAF01u, 0x6FC0u, 0x6E80u, 0xAE41u,
    0xAA01u, 0x6AC0u, 0x6B80u, 0xAB41u, 0x6900u, 0xA9C1u, 0xA881u, 0x6840u,
    0x7800u, 0xB8C1u, 0xB981u, 0x7940u, 0xBB01u, 0x7BC0u, 0x7A80u, 0xBA41u,
    0xBE01u, 0x7EC0u, 0x7F80u, 0xBF41u, 0x7D00u, 0xBDC1u, 0xBC81u, 0x7C40u,
    0xB401u, 0x74C0u, 0x7580u, 0xB541u, 0x7700u, 0xB7C1u, 0xB681u, 0x7640u,
    0x7200u, 0xB2C1u, 0xB381u, 0x7340u, 0xB101u, 0x71C0u, 0x7080u, 0xB041u,
    0x5000u, 0x90C1u, 0x9181u, 0x5140u, 0x9301u, 0x53C0u, 0x5280u, 0x9241u,
    0x9601u, 0x56C0u, 0x5780u, 0x9741u, 0x5500u, 0x95C1u, 0x9481u, 0x5440u,
    0x9C01u, 0x5CC0u, 0x5D80u, 0x9D41u, 0x5F00u, 0x9FC1u, 0x9E81u, 0x5E40u,
    0x5A00u, 0x9AC1u, 0x9B81u, 0x5B40u, 0x9901u, 0x59C0u, 0x5880u, 0x9841u,
    0x8801u, 0x48C0u, 0x4980u, 0x8941u, 0x4B00u, 0x8BC1u, 0x8A81u, 0x4A40u,
    0x4E00u, 0x8EC1u, 0x8F81u, 0x4F40u, 0x8D01u, 0x4DC0u, 0x4C80u, 0x8C41u,
    0x4400u, 0x84C1u, 0x8581u, 0x4540u, 0x8701u, 0x47C0u, 0x4680u, 0x8641u,
    0x8201u, 0x42C0u, 0x4380u, 0x8341u, 0x4100u, 0x81C1u, 0x8081u, 0x4040u
};

uint16_t iccoa_crc16_arc(const uint8_t *data, size_t len) {
    uint16_t crc = 0x0000u;
    if (!data && len > 0) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        crc = (uint16_t)((crc >> 8) ^ k_crc16_arc_table[(crc ^ data[i]) & 0xFFu]);
    }
    return crc;
}

/* ============================================================================
 * 2. UCar 20-Byte Header Pack / Unpack / ACK Builder
 * ============================================================================ */

int iccoa_ucar_pack_header(uint8_t out[ICCOA_UCAR_HEADER_SIZE], const iccoa_ucar_header_t *hdr) {
    if (!out || !hdr) {
        return ICCOA_ERR_INVAL;
    }
    if (hdr->total_len < ICCOA_UCAR_HEADER_SIZE || hdr->total_len > ICCOA_UCAR_MAX_MSG_LEN) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_wr_be32(out + 0, hdr->total_len);
    iccoa_wr_be32(out + 4, hdr->seq);
    iccoa_wr_be32(out + 8, hdr->timestamp);
    out[12] = (uint8_t)((hdr->source & 0x01u) |
                        ((hdr->data_format & 0x03u) << 1) |
                        ((hdr->msg_type & 0x03u) << 3));
    out[13] = hdr->category;
    iccoa_wr_be16(out + 14, hdr->method);
    iccoa_wr_be16(out + 16, hdr->reserved);
    uint16_t crc = iccoa_crc16_arc(out, 18);
    iccoa_wr_be16(out + 18, crc);
    return ICCOA_OK;
}

int iccoa_ucar_unpack_header(const uint8_t in[ICCOA_UCAR_HEADER_SIZE], iccoa_ucar_header_t *hdr) {
    if (!in || !hdr) {
        return ICCOA_ERR_INVAL;
    }
    uint16_t expected_crc = iccoa_rd_be16(in + 18);
    uint16_t actual_crc = iccoa_crc16_arc(in, 18);
    if (expected_crc != actual_crc) {
        return ICCOA_ERR_CRC;
    }
    uint32_t total_len = iccoa_rd_be32(in + 0);
    if (total_len < ICCOA_UCAR_HEADER_SIZE || total_len > ICCOA_UCAR_MAX_MSG_LEN) {
        return ICCOA_ERR_PROTO;
    }
    uint8_t flags = in[12];
    hdr->total_len   = total_len;
    hdr->seq         = iccoa_rd_be32(in + 4);
    hdr->timestamp   = iccoa_rd_be32(in + 8);
    hdr->source      = (uint8_t)(flags & 0x01u);
    hdr->data_format = (uint8_t)((flags >> 1) & 0x03u);
    hdr->msg_type    = (uint8_t)((flags >> 3) & 0x03u);
    hdr->category    = in[13];
    hdr->method      = iccoa_rd_be16(in + 14);
    hdr->reserved    = iccoa_rd_be16(in + 16);
    hdr->crc16       = expected_crc;
    return ICCOA_OK;
}

int iccoa_ucar_update_header_len(uint8_t hdr_buf[ICCOA_UCAR_HEADER_SIZE], uint32_t total_len) {
    if (!hdr_buf || total_len < ICCOA_UCAR_HEADER_SIZE || total_len > ICCOA_UCAR_MAX_MSG_LEN) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_wr_be32(hdr_buf + 0, total_len);
    uint16_t crc = iccoa_crc16_arc(hdr_buf, 18);
    iccoa_wr_be16(hdr_buf + 18, crc);
    return ICCOA_OK;
}

int iccoa_build_ack_header(uint8_t out[ICCOA_UCAR_HEADER_SIZE], uint32_t req_seq, uint32_t timestamp_sec) {
    if (!out) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_ucar_header_t ack;
    memset(&ack, 0, sizeof(ack));
    ack.total_len   = ICCOA_UCAR_HEADER_SIZE;
    ack.seq         = req_seq;
    ack.timestamp   = timestamp_sec;
    ack.source      = ICCOA_SRC_CAR;
    ack.data_format = ICCOA_FMT_RAW;   /* RAW = 0 */
    ack.msg_type    = ICCOA_MSG_RES;   /* RES = 2 */
    ack.category    = ICCOA_CAT_ACK;   /* ACK = 7 */
    ack.method      = 0;
    ack.reserved    = 0;
    return iccoa_ucar_pack_header(out, &ack);
}

int iccoa_ucar_build_packet(uint8_t *out, size_t out_cap, const iccoa_ucar_header_t *hdr,
                            const uint8_t *body, size_t body_len, size_t *out_len) {
    if (!out || !hdr || (!body && body_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    if (body_len > ICCOA_UCAR_MAX_MSG_LEN - ICCOA_UCAR_HEADER_SIZE) {
        return ICCOA_ERR_OVERFLOW;
    }
    size_t total = ICCOA_UCAR_HEADER_SIZE + body_len;
    if (total > out_cap) {
        return ICCOA_ERR_OVERFLOW;
    }
    iccoa_ucar_header_t h = *hdr;
    h.total_len = (uint32_t)total;
    int rc = iccoa_ucar_pack_header(out, &h);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (body_len > 0) {
        memcpy(out + ICCOA_UCAR_HEADER_SIZE, body, body_len);
    }
    if (out_len) {
        *out_len = total;
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 3. Lightweight Bounds-Safe Protobuf3 Wire Codec
 * ============================================================================ */

void iccoa_pb_w_init(iccoa_pb_writer_t *w, uint8_t *buf, size_t cap) {
    if (!w) return;
    w->buf = buf;
    w->cap = cap;
    w->pos = 0;
    w->err = ICCOA_OK;
}

static int pb_w_put_byte(iccoa_pb_writer_t *w, uint8_t b) {
    if (w->err != ICCOA_OK) {
        return w->err;
    }
    if (!w->buf || w->pos >= w->cap) {
        w->err = ICCOA_ERR_OVERFLOW;
        return w->err;
    }
    w->buf[w->pos++] = b;
    return ICCOA_OK;
}

static int pb_w_put_raw(iccoa_pb_writer_t *w, const uint8_t *src, size_t len) {
    if (w->err != ICCOA_OK) {
        return w->err;
    }
    if (len == 0) {
        return ICCOA_OK;
    }
    if (!w->buf || !src || len > w->cap - w->pos) {
        w->err = ICCOA_ERR_OVERFLOW;
        return w->err;
    }
    memcpy(w->buf + w->pos, src, len);
    w->pos += len;
    return ICCOA_OK;
}

int iccoa_pb_w_varint(iccoa_pb_writer_t *w, uint64_t val) {
    if (!w) return ICCOA_ERR_INVAL;
    if (w->err != ICCOA_OK) return w->err;
    do {
        uint8_t byte = (uint8_t)(val & 0x7Fu);
        val >>= 7;
        if (val != 0) {
            byte |= 0x80u;
        }
        if (pb_w_put_byte(w, byte) != ICCOA_OK) {
            return w->err;
        }
    } while (val != 0);
    return ICCOA_OK;
}

int iccoa_pb_w_tag(iccoa_pb_writer_t *w, uint32_t field_num, uint8_t wire_type) {
    if (!w || field_num == 0) {
        if (w && w->err == ICCOA_OK) w->err = ICCOA_ERR_INVAL;
        return ICCOA_ERR_INVAL;
    }
    return iccoa_pb_w_varint(w, ((uint64_t)field_num << 3) | (uint64_t)(wire_type & 0x07u));
}

int iccoa_pb_w_uint32(iccoa_pb_writer_t *w, uint32_t field_num, uint32_t val) {
    if (val == 0) return w ? w->err : ICCOA_ERR_INVAL;
    return iccoa_pb_w_uint32_opt(w, field_num, val, true);
}

int iccoa_pb_w_uint32_opt(iccoa_pb_writer_t *w, uint32_t field_num, uint32_t val, bool present) {
    if (!present) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_VARINT) != ICCOA_OK) return w->err;
    return iccoa_pb_w_varint(w, (uint64_t)val);
}

int iccoa_pb_w_int32(iccoa_pb_writer_t *w, uint32_t field_num, int32_t val) {
    if (val == 0) return w ? w->err : ICCOA_ERR_INVAL;
    return iccoa_pb_w_int32_opt(w, field_num, val, true);
}

int iccoa_pb_w_int32_opt(iccoa_pb_writer_t *w, uint32_t field_num, int32_t val, bool present) {
    if (!present) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_VARINT) != ICCOA_OK) return w->err;
    /* Protobuf spec: negative int32 is sign-extended to 64 bits */
    return iccoa_pb_w_varint(w, (uint64_t)(int64_t)val);
}

int iccoa_pb_w_uint64(iccoa_pb_writer_t *w, uint32_t field_num, uint64_t val) {
    if (val == 0) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_VARINT) != ICCOA_OK) return w->err;
    return iccoa_pb_w_varint(w, val);
}

int iccoa_pb_w_int64(iccoa_pb_writer_t *w, uint32_t field_num, int64_t val) {
    if (val == 0) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_VARINT) != ICCOA_OK) return w->err;
    return iccoa_pb_w_varint(w, (uint64_t)val);
}

int iccoa_pb_w_bool(iccoa_pb_writer_t *w, uint32_t field_num, bool val) {
    if (!val) return w ? w->err : ICCOA_ERR_INVAL;
    return iccoa_pb_w_bool_opt(w, field_num, val, true);
}

int iccoa_pb_w_bool_opt(iccoa_pb_writer_t *w, uint32_t field_num, bool val, bool present) {
    if (!present) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_VARINT) != ICCOA_OK) return w->err;
    return iccoa_pb_w_varint(w, val ? 1u : 0u);
}

int iccoa_pb_w_double(iccoa_pb_writer_t *w, uint32_t field_num, double val) {
    uint64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    if (bits == 0) return w ? w->err : ICCOA_ERR_INVAL;
    return iccoa_pb_w_double_opt(w, field_num, val, true);
}

int iccoa_pb_w_double_opt(iccoa_pb_writer_t *w, uint32_t field_num, double val, bool present) {
    if (!present) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_FIXED64) != ICCOA_OK) return w->err;
    uint8_t raw[8];
    iccoa_wr_f64_le(raw, val);
    return pb_w_put_raw(w, raw, sizeof(raw));
}

int iccoa_pb_w_float(iccoa_pb_writer_t *w, uint32_t field_num, float val) {
    uint32_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    if (bits == 0) return w ? w->err : ICCOA_ERR_INVAL;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_FIXED32) != ICCOA_OK) return w->err;
    uint8_t raw[4];
    iccoa_wr_f32_le(raw, val);
    return pb_w_put_raw(w, raw, sizeof(raw));
}

int iccoa_pb_w_bytes(iccoa_pb_writer_t *w, uint32_t field_num, const uint8_t *data, size_t len) {
    if (len == 0) return w ? w->err : ICCOA_ERR_INVAL;
    if (!data) {
        if (w && w->err == ICCOA_OK) w->err = ICCOA_ERR_INVAL;
        return ICCOA_ERR_INVAL;
    }
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_LEN) != ICCOA_OK) return w->err;
    if (iccoa_pb_w_varint(w, (uint64_t)len) != ICCOA_OK) return w->err;
    return pb_w_put_raw(w, data, len);
}

int iccoa_pb_w_string(iccoa_pb_writer_t *w, uint32_t field_num, const char *str) {
    if (!str || str[0] == '\0') return w ? w->err : ICCOA_ERR_INVAL;
    return iccoa_pb_w_bytes(w, field_num, (const uint8_t *)str, strlen(str));
}

int iccoa_pb_w_string_opt(iccoa_pb_writer_t *w, uint32_t field_num, const char *str, bool present) {
    if (!present) return w ? w->err : ICCOA_ERR_INVAL;
    size_t len = str ? strlen(str) : 0;
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_LEN) != ICCOA_OK) return w->err;
    if (iccoa_pb_w_varint(w, (uint64_t)len) != ICCOA_OK) return w->err;
    return len > 0 ? pb_w_put_raw(w, (const uint8_t *)str, len) : ICCOA_OK;
}

int iccoa_pb_w_submsg(iccoa_pb_writer_t *w, uint32_t field_num, const uint8_t *encoded, size_t len) {
    if (!encoded && len > 0) {
        if (w && w->err == ICCOA_OK) w->err = ICCOA_ERR_INVAL;
        return ICCOA_ERR_INVAL;
    }
    if (iccoa_pb_w_tag(w, field_num, ICCOA_PB_WT_LEN) != ICCOA_OK) return w->err;
    if (iccoa_pb_w_varint(w, (uint64_t)len) != ICCOA_OK) return w->err;
    return len > 0 ? pb_w_put_raw(w, encoded, len) : ICCOA_OK;
}

/* --- Reader --- */

void iccoa_pb_r_init(iccoa_pb_reader_t *r, const uint8_t *data, size_t len) {
    if (!r) return;
    r->data = data;
    r->len  = len;
    r->pos  = 0;
}

int iccoa_pb_r_varint(iccoa_pb_reader_t *r, uint64_t *out) {
    if (!r || !out) return ICCOA_ERR_INVAL;
    uint64_t result = 0;
    unsigned shift = 0;
    for (int i = 0; i < 10; i++) {
        if (r->pos >= r->len) {
            return ICCOA_ERR_PROTO;
        }
        uint8_t b = r->data[r->pos++];
        if (i == 9 && (b & 0xFEu) != 0) {
            /* 10th byte may only carry bit 0 (64-bit overflow) */
            return ICCOA_ERR_PROTO;
        }
        result |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = result;
            return ICCOA_OK;
        }
        shift += 7;
    }
    return ICCOA_ERR_PROTO;
}

int iccoa_pb_r_tag(iccoa_pb_reader_t *r, uint32_t *field_num, uint8_t *wire_type) {
    if (!r || !field_num || !wire_type) return ICCOA_ERR_INVAL;
    uint64_t tag = 0;
    int rc = iccoa_pb_r_varint(r, &tag);
    if (rc != ICCOA_OK) return rc;
    uint64_t fn = tag >> 3;
    if (fn == 0 || fn > 0x1FFFFFFFu) {
        return ICCOA_ERR_PROTO;
    }
    *field_num = (uint32_t)fn;
    *wire_type = (uint8_t)(tag & 0x07u);
    return ICCOA_OK;
}

int iccoa_pb_r_fixed64(iccoa_pb_reader_t *r, uint64_t *out) {
    if (!r || !out) return ICCOA_ERR_INVAL;
    if (8u > r->len - r->pos) return ICCOA_ERR_PROTO;
    *out = iccoa_rd_le64(r->data + r->pos);
    r->pos += 8u;
    return ICCOA_OK;
}

int iccoa_pb_r_double(iccoa_pb_reader_t *r, double *out) {
    if (!r || !out) return ICCOA_ERR_INVAL;
    if (8u > r->len - r->pos) return ICCOA_ERR_PROTO;
    *out = iccoa_rd_f64_le(r->data + r->pos);
    r->pos += 8u;
    return ICCOA_OK;
}

int iccoa_pb_r_fixed32(iccoa_pb_reader_t *r, uint32_t *out) {
    if (!r || !out) return ICCOA_ERR_INVAL;
    if (4u > r->len - r->pos) return ICCOA_ERR_PROTO;
    *out = iccoa_rd_le32(r->data + r->pos);
    r->pos += 4u;
    return ICCOA_OK;
}

int iccoa_pb_r_float(iccoa_pb_reader_t *r, float *out) {
    if (!r || !out) return ICCOA_ERR_INVAL;
    if (4u > r->len - r->pos) return ICCOA_ERR_PROTO;
    *out = iccoa_rd_f32_le(r->data + r->pos);
    r->pos += 4u;
    return ICCOA_OK;
}

int iccoa_pb_r_bytes(iccoa_pb_reader_t *r, const uint8_t **ptr, size_t *out_len) {
    if (!r || !ptr || !out_len) return ICCOA_ERR_INVAL;
    uint64_t slen = 0;
    int rc = iccoa_pb_r_varint(r, &slen);
    if (rc != ICCOA_OK) return rc;
    if (slen > (uint64_t)(r->len - r->pos)) {
        return ICCOA_ERR_PROTO;
    }
    *ptr = r->data + r->pos;
    *out_len = (size_t)slen;
    r->pos += (size_t)slen;
    return ICCOA_OK;
}

int iccoa_pb_r_string_copy(iccoa_pb_reader_t *r, char *dst, size_t dst_size) {
    const uint8_t *p = NULL;
    size_t slen = 0;
    int rc = iccoa_pb_r_bytes(r, &p, &slen);
    if (rc != ICCOA_OK) return rc;
    if (dst && dst_size > 0) {
        size_t copy_len = ICCOA_MIN(slen, dst_size - 1u);
        if (copy_len > 0) {
            memcpy(dst, p, copy_len);
        }
        dst[copy_len] = '\0';
    }
    return ICCOA_OK;
}

int iccoa_pb_r_submsg(iccoa_pb_reader_t *r, iccoa_pb_reader_t *sub) {
    const uint8_t *p = NULL;
    size_t slen = 0;
    int rc = iccoa_pb_r_bytes(r, &p, &slen);
    if (rc != ICCOA_OK) return rc;
    iccoa_pb_r_init(sub, p, slen);
    return ICCOA_OK;
}

int iccoa_pb_r_skip(iccoa_pb_reader_t *r, uint8_t wire_type) {
    if (!r) return ICCOA_ERR_INVAL;
    switch (wire_type) {
        case ICCOA_PB_WT_VARINT: {
            uint64_t tmp = 0;
            return iccoa_pb_r_varint(r, &tmp);
        }
        case ICCOA_PB_WT_FIXED64: {
            if (8u > r->len - r->pos) return ICCOA_ERR_PROTO;
            r->pos += 8u;
            return ICCOA_OK;
        }
        case ICCOA_PB_WT_LEN: {
            const uint8_t *p = NULL;
            size_t slen = 0;
            return iccoa_pb_r_bytes(r, &p, &slen);
        }
        case ICCOA_PB_WT_FIXED32: {
            if (4u > r->len - r->pos) return ICCOA_ERR_PROTO;
            r->pos += 4u;
            return ICCOA_OK;
        }
        default:
            return ICCOA_ERR_PROTO;
    }
}

/* Internal helpers for fixed-buffer bytes decode & wire-type assertions */
static int pb_r_bytes_copy(iccoa_pb_reader_t *r, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    const uint8_t *p = NULL;
    size_t slen = 0;
    int rc = iccoa_pb_r_bytes(r, &p, &slen);
    if (rc != ICCOA_OK) return rc;
    if (slen > dst_cap) {
        return ICCOA_ERR_OVERFLOW;
    }
    if (slen > 0) {
        memcpy(dst, p, slen);
    }
    *out_len = slen;
    return ICCOA_OK;
}

static int pb_finish_write(const iccoa_pb_writer_t *w, size_t *out_len) {
    if (w->err != ICCOA_OK) {
        return w->err;
    }
    if (out_len) {
        *out_len = w->pos;
    }
    return ICCOA_OK;
}

#define PB_EXPECT_WT(wt, expected) \
    do { if ((wt) != (expected)) return ICCOA_ERR_PROTO; } while (0)

#define PB_READ_VARINT_I32(r, wt, dst) \
    do { \
        PB_EXPECT_WT(wt, ICCOA_PB_WT_VARINT); \
        uint64_t _v = 0; \
        int _rc = iccoa_pb_r_varint((r), &_v); \
        if (_rc != ICCOA_OK) return _rc; \
        (dst) = (int32_t)_v; \
    } while (0)

#define PB_READ_VARINT_U32(r, wt, dst) \
    do { \
        PB_EXPECT_WT(wt, ICCOA_PB_WT_VARINT); \
        uint64_t _v = 0; \
        int _rc = iccoa_pb_r_varint((r), &_v); \
        if (_rc != ICCOA_OK) return _rc; \
        (dst) = (uint32_t)_v; \
    } while (0)

#define PB_READ_VARINT_U64(r, wt, dst) \
    do { \
        PB_EXPECT_WT(wt, ICCOA_PB_WT_VARINT); \
        uint64_t _v = 0; \
        int _rc = iccoa_pb_r_varint((r), &_v); \
        if (_rc != ICCOA_OK) return _rc; \
        (dst) = _v; \
    } while (0)

#define PB_READ_VARINT_BOOL(r, wt, dst) \
    do { \
        PB_EXPECT_WT(wt, ICCOA_PB_WT_VARINT); \
        uint64_t _v = 0; \
        int _rc = iccoa_pb_r_varint((r), &_v); \
        if (_rc != ICCOA_OK) return _rc; \
        (dst) = (_v != 0); \
    } while (0)

#define PB_READ_DOUBLE(r, wt, dst) \
    do { \
        PB_EXPECT_WT(wt, ICCOA_PB_WT_FIXED64); \
        int _rc = iccoa_pb_r_double((r), &(dst)); \
        if (_rc != ICCOA_OK) return _rc; \
    } while (0)

/* ============================================================================
 * 4. AUTH Messages (cat = 3)
 * ============================================================================ */

int iccoa_pb_encode_auth_request(const iccoa_pb_auth_request_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->version);
    iccoa_pb_w_bytes(&w, 2, msg->auth_pk, msg->auth_pk_len);
    iccoa_pb_w_bytes(&w, 3, msg->auth_pk_hmac, msg->auth_pk_hmac_len);
    iccoa_pb_w_bytes(&w, 4, msg->agreement_pk, msg->agreement_pk_len);
    iccoa_pb_w_bytes(&w, 5, msg->agreement_pk_sig, msg->agreement_pk_sig_len);
    iccoa_pb_w_bytes(&w, 6, msg->random, msg->random_len);
    iccoa_pb_w_bytes(&w, 7, msg->id, msg->id_len);
    iccoa_pb_w_string(&w, 8, msg->model);
    iccoa_pb_w_bool(&w, 9, msg->user_confirmed);
    iccoa_pb_w_int32_opt(&w, 10, msg->work_modes, msg->has_work_modes);
    iccoa_pb_w_string_opt(&w, 11, msg->product_name, msg->has_product_name);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_auth_request(const uint8_t *data, size_t len, iccoa_pb_auth_request_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->version); break;
            case 2: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->auth_pk, sizeof(msg->auth_pk), &msg->auth_pk_len); if (rc != ICCOA_OK) return rc; break;
            case 3: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->auth_pk_hmac, sizeof(msg->auth_pk_hmac), &msg->auth_pk_hmac_len); if (rc != ICCOA_OK) return rc; break;
            case 4: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->agreement_pk, sizeof(msg->agreement_pk), &msg->agreement_pk_len); if (rc != ICCOA_OK) return rc; break;
            case 5: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->agreement_pk_sig, sizeof(msg->agreement_pk_sig), &msg->agreement_pk_sig_len); if (rc != ICCOA_OK) return rc; break;
            case 6: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->random, sizeof(msg->random), &msg->random_len); if (rc != ICCOA_OK) return rc; break;
            case 7: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->id, sizeof(msg->id), &msg->id_len); if (rc != ICCOA_OK) return rc; break;
            case 8: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->model, sizeof(msg->model)); if (rc != ICCOA_OK) return rc; break;
            case 9: PB_READ_VARINT_BOOL(&r, wt, msg->user_confirmed); break;
            case 10: PB_READ_VARINT_I32(&r, wt, msg->work_modes); msg->has_work_modes = true; break;
            case 11: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->product_name, sizeof(msg->product_name)); if (rc != ICCOA_OK) return rc; msg->has_product_name = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_auth_response(const iccoa_pb_auth_response_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->version);
    iccoa_pb_w_bytes(&w, 2, msg->auth_pk, msg->auth_pk_len);
    iccoa_pb_w_bytes(&w, 3, msg->auth_pk_hmac, msg->auth_pk_hmac_len);
    iccoa_pb_w_bytes(&w, 4, msg->agreement_pk, msg->agreement_pk_len);
    iccoa_pb_w_bytes(&w, 5, msg->agreement_pk_sig, msg->agreement_pk_sig_len);
    iccoa_pb_w_bytes(&w, 6, msg->random, msg->random_len);
    iccoa_pb_w_int32(&w, 7, msg->result);
    iccoa_pb_w_int32_opt(&w, 8, msg->work_modes, msg->has_work_modes);
    iccoa_pb_w_int32_opt(&w, 9, msg->day_or_night_mode, msg->has_day_or_night_mode);
    iccoa_pb_w_string_opt(&w, 10, msg->screen_info, msg->has_screen_info);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_auth_response(const uint8_t *data, size_t len, iccoa_pb_auth_response_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->version); break;
            case 2: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->auth_pk, sizeof(msg->auth_pk), &msg->auth_pk_len); if (rc != ICCOA_OK) return rc; break;
            case 3: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->auth_pk_hmac, sizeof(msg->auth_pk_hmac), &msg->auth_pk_hmac_len); if (rc != ICCOA_OK) return rc; break;
            case 4: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->agreement_pk, sizeof(msg->agreement_pk), &msg->agreement_pk_len); if (rc != ICCOA_OK) return rc; break;
            case 5: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->agreement_pk_sig, sizeof(msg->agreement_pk_sig), &msg->agreement_pk_sig_len); if (rc != ICCOA_OK) return rc; break;
            case 6: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->random, sizeof(msg->random), &msg->random_len); if (rc != ICCOA_OK) return rc; break;
            case 7: PB_READ_VARINT_I32(&r, wt, msg->result); break;
            case 8: PB_READ_VARINT_I32(&r, wt, msg->work_modes); msg->has_work_modes = true; break;
            case 9: PB_READ_VARINT_I32(&r, wt, msg->day_or_night_mode); msg->has_day_or_night_mode = true; break;
            case 10: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->screen_info, sizeof(msg->screen_info)); if (rc != ICCOA_OK) return rc; msg->has_screen_info = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_auth_confirm(const iccoa_pb_auth_confirm_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bytes(&w, 1, msg->cipher, msg->cipher_len);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_auth_confirm(const uint8_t *data, size_t len, iccoa_pb_auth_confirm_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_bytes(&r, &msg->cipher, &msg->cipher_len); if (rc != ICCOA_OK) return rc; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 5. CONTROL Messages (cat = 1)
 * ============================================================================ */

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void iccoa_pb_get_ucar_config_res_from_config(iccoa_pb_get_ucar_config_res_t *res,
                                              const iccoa_config_t *cfg) {
    if (!res || !cfg) return;
    memset(res, 0, sizeof(*res));
    memcpy(res->car_br_mac, cfg->car_id_bytes, 6);
    res->car_br_mac_len        = 6;
    res->screen_width          = (int32_t)cfg->screen_w;
    res->screen_height         = (int32_t)cfg->screen_h;
    res->dpi                   = (int32_t)cfg->dpi;
    res->video_display_width   = (int32_t)cfg->video_w;
    res->video_display_height  = (int32_t)cfg->video_h;
    res->fps                   = (int32_t)cfg->fps;
    res->is_support_p2p        = false;
    res->is_support_soft_ap    = false;
    res->is_data_trans_mode    = false;
    res->default_5g_channel    = 149;
    res->is_support_camera     = false;
    res->is_support_mic        = cfg->support_mic;
    res->is_support_low_latency = cfg->support_low_latency;
    res->is_support_voice_waken = cfg->support_voice_waken;

    /* Convert up to 4 hex chars of vendor_data to 2 raw bytes */
    uint8_t vd[2] = { 0, 0 };
    char vbuf[5] = "0000";
    size_t vlen = strlen(cfg->vendor_data);
    for (size_t i = 0; i < ICCOA_MIN(vlen, 4u); i++) {
        vbuf[i] = cfg->vendor_data[i];
    }
    int n0 = hex_nibble(vbuf[0]), n1 = hex_nibble(vbuf[1]);
    int n2 = hex_nibble(vbuf[2]), n3 = hex_nibble(vbuf[3]);
    if (n0 >= 0 && n1 >= 0) vd[0] = (uint8_t)((n0 << 4) | n1);
    if (n2 >= 0 && n3 >= 0) vd[1] = (uint8_t)((n2 << 4) | n3);
    memcpy(res->car_custom_field, vd, 2);
    res->car_custom_field_len  = 2;

    snprintf(res->sdk_version, sizeof(res->sdk_version), "%s", cfg->sdk_version);
    res->has_work_modes         = true;
    res->work_modes             = (int32_t)cfg->work_modes;
    res->has_is_support_poi_nav = true;
    res->is_support_poi_nav     = false;
    res->has_is_support_rotation = true;
    res->is_support_rotation    = false;
    res->has_is_support_home_key = true;
    res->is_support_home_key    = true;
    res->has_is_support_back_key = true;
    res->is_support_back_key    = true;
    res->has_is_support_hevc    = true;
    res->is_support_hevc        = cfg->support_hevc; /* MUST be false on Tegra K1 */
    res->has_real_dpi           = true;
    res->real_dpi               = (int32_t)cfg->real_dpi;
}

int iccoa_pb_encode_heartbeat(const iccoa_pb_heartbeat_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_uint64(&w, 1, msg->timestamp);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_heartbeat(const uint8_t *data, size_t len, iccoa_pb_heartbeat_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        if (fn == 1) {
            PB_READ_VARINT_U64(&r, wt, msg->timestamp);
        } else {
            rc = iccoa_pb_r_skip(&r, wt);
            if (rc != ICCOA_OK) return rc;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_get_ucar_config_req(const iccoa_pb_get_ucar_config_req_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    (void)msg; (void)out; (void)cap;
    if (out_len) *out_len = 0;
    return ICCOA_OK;
}

int iccoa_pb_decode_get_ucar_config_req(const uint8_t *data, size_t len, iccoa_pb_get_ucar_config_req_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        rc = iccoa_pb_r_skip(&r, wt);
        if (rc != ICCOA_OK) return rc;
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_get_ucar_config_res(const iccoa_pb_get_ucar_config_res_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bytes(&w, 1, msg->car_br_mac, msg->car_br_mac_len);
    iccoa_pb_w_int32(&w, 2, msg->screen_width);
    iccoa_pb_w_int32(&w, 3, msg->screen_height);
    iccoa_pb_w_int32(&w, 4, msg->dpi);
    iccoa_pb_w_int32(&w, 5, msg->video_display_width);
    iccoa_pb_w_int32(&w, 6, msg->video_display_height);
    iccoa_pb_w_int32(&w, 7, msg->fps);
    iccoa_pb_w_bool(&w, 8, msg->is_support_p2p);
    iccoa_pb_w_bool(&w, 9, msg->is_support_soft_ap);
    iccoa_pb_w_bool(&w, 10, msg->is_data_trans_mode);
    iccoa_pb_w_int32(&w, 11, msg->default_5g_channel);
    iccoa_pb_w_bool(&w, 12, msg->is_support_camera);
    iccoa_pb_w_bool(&w, 13, msg->is_support_mic);
    iccoa_pb_w_bool(&w, 14, msg->is_support_low_latency);
    iccoa_pb_w_bool(&w, 15, msg->is_support_voice_waken);
    iccoa_pb_w_bytes(&w, 16, msg->car_custom_field, msg->car_custom_field_len);
    iccoa_pb_w_string(&w, 17, msg->sdk_version);
    iccoa_pb_w_int32_opt(&w, 18, msg->work_modes, msg->has_work_modes);
    iccoa_pb_w_bool_opt(&w, 19, msg->is_support_poi_nav, msg->has_is_support_poi_nav);
    iccoa_pb_w_bool_opt(&w, 20, msg->is_support_rotation, msg->has_is_support_rotation);
    iccoa_pb_w_bool_opt(&w, 21, msg->is_support_home_key, msg->has_is_support_home_key);
    iccoa_pb_w_bool_opt(&w, 22, msg->is_support_back_key, msg->has_is_support_back_key);
    iccoa_pb_w_bool_opt(&w, 23, msg->is_support_hevc, msg->has_is_support_hevc);
    iccoa_pb_w_int32_opt(&w, 24, msg->real_dpi, msg->has_real_dpi);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_get_ucar_config_res(const uint8_t *data, size_t len, iccoa_pb_get_ucar_config_res_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->car_br_mac, sizeof(msg->car_br_mac), &msg->car_br_mac_len); if (rc != ICCOA_OK) return rc; break;
            case 2:  PB_READ_VARINT_I32(&r, wt, msg->screen_width); break;
            case 3:  PB_READ_VARINT_I32(&r, wt, msg->screen_height); break;
            case 4:  PB_READ_VARINT_I32(&r, wt, msg->dpi); break;
            case 5:  PB_READ_VARINT_I32(&r, wt, msg->video_display_width); break;
            case 6:  PB_READ_VARINT_I32(&r, wt, msg->video_display_height); break;
            case 7:  PB_READ_VARINT_I32(&r, wt, msg->fps); break;
            case 8:  PB_READ_VARINT_BOOL(&r, wt, msg->is_support_p2p); break;
            case 9:  PB_READ_VARINT_BOOL(&r, wt, msg->is_support_soft_ap); break;
            case 10: PB_READ_VARINT_BOOL(&r, wt, msg->is_data_trans_mode); break;
            case 11: PB_READ_VARINT_I32(&r, wt, msg->default_5g_channel); break;
            case 12: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_camera); break;
            case 13: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_mic); break;
            case 14: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_low_latency); break;
            case 15: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_voice_waken); break;
            case 16: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = pb_r_bytes_copy(&r, msg->car_custom_field, sizeof(msg->car_custom_field), &msg->car_custom_field_len); if (rc != ICCOA_OK) return rc; break;
            case 17: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->sdk_version, sizeof(msg->sdk_version)); if (rc != ICCOA_OK) return rc; break;
            case 18: PB_READ_VARINT_I32(&r, wt, msg->work_modes); msg->has_work_modes = true; break;
            case 19: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_poi_nav); msg->has_is_support_poi_nav = true; break;
            case 20: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_rotation); msg->has_is_support_rotation = true; break;
            case 21: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_home_key); msg->has_is_support_home_key = true; break;
            case 22: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_back_key); msg->has_is_support_back_key = true; break;
            case 23: PB_READ_VARINT_BOOL(&r, wt, msg->is_support_hevc); msg->has_is_support_hevc = true; break;
            case 24: PB_READ_VARINT_I32(&r, wt, msg->real_dpi); msg->has_real_dpi = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_car_foreground(const iccoa_pb_car_foreground_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_uint64(&w, 1, msg->timestamp);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_car_foreground(const uint8_t *data, size_t len, iccoa_pb_car_foreground_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_heartbeat_t tmp;
    int rc = iccoa_pb_decode_heartbeat(data, len, &tmp);
    if (rc == ICCOA_OK) msg->timestamp = tmp.timestamp;
    return rc;
}

int iccoa_pb_encode_car_background(const iccoa_pb_car_background_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_uint64(&w, 1, msg->timestamp);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_car_background(const uint8_t *data, size_t len, iccoa_pb_car_background_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_heartbeat_t tmp;
    int rc = iccoa_pb_decode_heartbeat(data, len, &tmp);
    if (rc == ICCOA_OK) msg->timestamp = tmp.timestamp;
    return rc;
}

int iccoa_pb_encode_notify_mirror_state(const iccoa_pb_notify_mirror_state_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->mirror_state);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_mirror_state(const uint8_t *data, size_t len, iccoa_pb_notify_mirror_state_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        if (fn == 1) {
            PB_READ_VARINT_I32(&r, wt, msg->mirror_state);
        } else {
            rc = iccoa_pb_r_skip(&r, wt);
            if (rc != ICCOA_OK) return rc;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_notify_audio_player_state(const iccoa_pb_notify_audio_player_state_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->type);
    iccoa_pb_w_int32(&w, 2, msg->state);
    iccoa_pb_w_int32(&w, 3, msg->sample_rate);
    iccoa_pb_w_int32(&w, 4, msg->channel_mask);
    iccoa_pb_w_int32(&w, 5, msg->encoding_format);
    iccoa_pb_w_string_opt(&w, 6, msg->mime_type, msg->has_mime_type);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_audio_player_state(const uint8_t *data, size_t len, iccoa_pb_notify_audio_player_state_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->type); break;
            case 2: PB_READ_VARINT_I32(&r, wt, msg->state); break;
            case 3: PB_READ_VARINT_I32(&r, wt, msg->sample_rate); break;
            case 4: PB_READ_VARINT_I32(&r, wt, msg->channel_mask); break;
            case 5: PB_READ_VARINT_I32(&r, wt, msg->encoding_format); break;
            case 6: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->mime_type, sizeof(msg->mime_type)); if (rc != ICCOA_OK) return rc; msg->has_mime_type = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_notify_mic_state(const iccoa_pb_notify_mic_state_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bool(&w, 1, msg->state);
    iccoa_pb_w_int32(&w, 2, msg->sample_rate);
    iccoa_pb_w_int32(&w, 3, msg->channel_mask);
    iccoa_pb_w_int32(&w, 4, msg->encoding_format);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_mic_state(const uint8_t *data, size_t len, iccoa_pb_notify_mic_state_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_BOOL(&r, wt, msg->state); break;
            case 2: PB_READ_VARINT_I32(&r, wt, msg->sample_rate); break;
            case 3: PB_READ_VARINT_I32(&r, wt, msg->channel_mask); break;
            case 4: PB_READ_VARINT_I32(&r, wt, msg->encoding_format); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_notify_phone_state(const iccoa_pb_notify_phone_state_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->cs);
    iccoa_pb_w_bool(&w, 2, msg->is_screen_locked);
    iccoa_pb_w_bool(&w, 3, msg->is_wechat_qq_call);
    iccoa_pb_w_bool(&w, 4, msg->is_voice_assistant_active);
    iccoa_pb_w_bool_opt(&w, 5, msg->is_low_power, msg->has_is_low_power);
    iccoa_pb_w_bool_opt(&w, 6, msg->is_overheat, msg->has_is_overheat);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_phone_state(const uint8_t *data, size_t len, iccoa_pb_notify_phone_state_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->cs); break;
            case 2: PB_READ_VARINT_BOOL(&r, wt, msg->is_screen_locked); break;
            case 3: PB_READ_VARINT_BOOL(&r, wt, msg->is_wechat_qq_call); break;
            case 4: PB_READ_VARINT_BOOL(&r, wt, msg->is_voice_assistant_active); break;
            case 5: PB_READ_VARINT_BOOL(&r, wt, msg->is_low_power); msg->has_is_low_power = true; break;
            case 6: PB_READ_VARINT_BOOL(&r, wt, msg->is_overheat); msg->has_is_overheat = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_call_info(const iccoa_pb_call_info_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->call_state);
    iccoa_pb_w_string(&w, 2, msg->number);
    iccoa_pb_w_string(&w, 3, msg->name);
    iccoa_pb_w_bool(&w, 4, msg->is_ip_call);
    iccoa_pb_w_bool(&w, 5, msg->is_need_show_floating_window);
    iccoa_pb_w_int32(&w, 6, msg->connected_time);
    iccoa_pb_w_int32(&w, 7, msg->in_call_app_id);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_call_info(const uint8_t *data, size_t len, iccoa_pb_call_info_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->call_state); break;
            case 2: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->number, sizeof(msg->number)); if (rc != ICCOA_OK) return rc; break;
            case 3: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->name, sizeof(msg->name)); if (rc != ICCOA_OK) return rc; break;
            case 4: PB_READ_VARINT_BOOL(&r, wt, msg->is_ip_call); break;
            case 5: PB_READ_VARINT_BOOL(&r, wt, msg->is_need_show_floating_window); break;
            case 6: PB_READ_VARINT_I32(&r, wt, msg->connected_time); break;
            case 7: PB_READ_VARINT_I32(&r, wt, msg->in_call_app_id); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_notify_music_info(const iccoa_pb_notify_music_info_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_string(&w, 1, msg->artist_name);
    iccoa_pb_w_string(&w, 2, msg->album_name);
    iccoa_pb_w_string(&w, 3, msg->cover_art);
    iccoa_pb_w_string(&w, 4, msg->lyrics);
    iccoa_pb_w_uint64(&w, 5, msg->playing_times_ms);
    iccoa_pb_w_string(&w, 6, msg->title);
    iccoa_pb_w_string(&w, 7, msg->author_name);
    iccoa_pb_w_string(&w, 8, msg->writer_name);
    iccoa_pb_w_string(&w, 9, msg->composer_name);
    iccoa_pb_w_int32(&w, 10, msg->playing_current_time_ms);
    iccoa_pb_w_bool(&w, 11, msg->is_favorite);
    iccoa_pb_w_bool(&w, 12, msg->is_playing);
    if (msg->has_cover_art_bitmap && msg->cover_art_bitmap && msg->cover_art_bitmap_len > 0) {
        iccoa_pb_w_bytes(&w, 13, msg->cover_art_bitmap, msg->cover_art_bitmap_len);
    }
    iccoa_pb_w_int32_opt(&w, 14, msg->id, msg->has_id);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_music_info(const uint8_t *data, size_t len, iccoa_pb_notify_music_info_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->artist_name, sizeof(msg->artist_name)); if (rc != ICCOA_OK) return rc; break;
            case 2:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->album_name, sizeof(msg->album_name)); if (rc != ICCOA_OK) return rc; break;
            case 3:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->cover_art, sizeof(msg->cover_art)); if (rc != ICCOA_OK) return rc; break;
            case 4:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->lyrics, sizeof(msg->lyrics)); if (rc != ICCOA_OK) return rc; break;
            case 5:  PB_READ_VARINT_U64(&r, wt, msg->playing_times_ms); break;
            case 6:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->title, sizeof(msg->title)); if (rc != ICCOA_OK) return rc; break;
            case 7:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->author_name, sizeof(msg->author_name)); if (rc != ICCOA_OK) return rc; break;
            case 8:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->writer_name, sizeof(msg->writer_name)); if (rc != ICCOA_OK) return rc; break;
            case 9:  PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->composer_name, sizeof(msg->composer_name)); if (rc != ICCOA_OK) return rc; break;
            case 10: PB_READ_VARINT_I32(&r, wt, msg->playing_current_time_ms); break;
            case 11: PB_READ_VARINT_BOOL(&r, wt, msg->is_favorite); break;
            case 12: PB_READ_VARINT_BOOL(&r, wt, msg->is_playing); break;
            case 13: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_bytes(&r, &msg->cover_art_bitmap, &msg->cover_art_bitmap_len); if (rc != ICCOA_OK) return rc; msg->has_cover_art_bitmap = true; break;
            case 14: PB_READ_VARINT_I32(&r, wt, msg->id); msg->has_id = true; break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_notify_nav_info(const iccoa_pb_notify_nav_info_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bool(&w, 1, msg->is_navigating);
    if (msg->direction_icon && msg->direction_icon_len > 0) {
        iccoa_pb_w_bytes(&w, 2, msg->direction_icon, msg->direction_icon_len);
    }
    iccoa_pb_w_string(&w, 3, msg->distance);
    iccoa_pb_w_string(&w, 4, msg->distance_unit);
    iccoa_pb_w_string(&w, 5, msg->operation);
    iccoa_pb_w_string(&w, 6, msg->where);
    iccoa_pb_w_string(&w, 7, msg->title1);
    iccoa_pb_w_string(&w, 8, msg->title2);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_notify_nav_info(const uint8_t *data, size_t len, iccoa_pb_notify_nav_info_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_BOOL(&r, wt, msg->is_navigating); break;
            case 2: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_bytes(&r, &msg->direction_icon, &msg->direction_icon_len); if (rc != ICCOA_OK) return rc; break;
            case 3: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->distance, sizeof(msg->distance)); if (rc != ICCOA_OK) return rc; break;
            case 4: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->distance_unit, sizeof(msg->distance_unit)); if (rc != ICCOA_OK) return rc; break;
            case 5: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->operation, sizeof(msg->operation)); if (rc != ICCOA_OK) return rc; break;
            case 6: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->where, sizeof(msg->where)); if (rc != ICCOA_OK) return rc; break;
            case 7: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->title1, sizeof(msg->title1)); if (rc != ICCOA_OK) return rc; break;
            case 8: PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN); rc = iccoa_pb_r_string_copy(&r, msg->title2, sizeof(msg->title2)); if (rc != ICCOA_OK) return rc; break;
            default:
                msg->unknown_field_count++;
                if (fn < 32u) msg->unknown_field_mask |= (1u << fn);
                rc = iccoa_pb_r_skip(&r, wt);
                if (rc != ICCOA_OK) return rc;
                break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_custom_key_event(const iccoa_pb_custom_key_event_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->action);
    iccoa_pb_w_int32(&w, 2, msg->keycode);
    iccoa_pb_w_int32(&w, 3, msg->meta_state);
    iccoa_pb_w_uint64(&w, 4, msg->timestamp);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_custom_key_event(const uint8_t *data, size_t len, iccoa_pb_custom_key_event_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->action); break;
            case 2: PB_READ_VARINT_I32(&r, wt, msg->keycode); break;
            case 3: PB_READ_VARINT_I32(&r, wt, msg->meta_state); break;
            case 4: PB_READ_VARINT_U64(&r, wt, msg->timestamp); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_switch_day_night(const iccoa_pb_switch_day_night_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->mode);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_switch_day_night(const uint8_t *data, size_t len, iccoa_pb_switch_day_night_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        if (fn == 1) {
            PB_READ_VARINT_I32(&r, wt, msg->mode);
        } else {
            rc = iccoa_pb_r_skip(&r, wt);
            if (rc != ICCOA_OK) return rc;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_disconnect(const iccoa_pb_disconnect_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    (void)msg; (void)out; (void)cap;
    if (out_len) *out_len = 0;
    return ICCOA_OK;
}

int iccoa_pb_decode_disconnect(const uint8_t *data, size_t len, iccoa_pb_disconnect_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        rc = iccoa_pb_r_skip(&r, wt);
        if (rc != ICCOA_OK) return rc;
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 6. SENSOR Messages (cat = 2)
 * ============================================================================ */

int iccoa_pb_encode_sensor_gps(const iccoa_pb_sensor_gps_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_double(&w, 1, msg->altitude);
    iccoa_pb_w_double(&w, 2, msg->latitude);
    iccoa_pb_w_double(&w, 3, msg->longitude);
    iccoa_pb_w_uint32(&w, 4, msg->antenna_state);
    iccoa_pb_w_uint32(&w, 5, msg->pdop);
    iccoa_pb_w_uint32(&w, 6, msg->speed);
    iccoa_pb_w_uint32(&w, 7, msg->heading);
    iccoa_pb_w_uint32(&w, 8, msg->sats_used);
    iccoa_pb_w_uint32(&w, 9, msg->sats_visible);
    iccoa_pb_w_uint64(&w, 10, msg->timestamp);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_sensor_gps(const uint8_t *data, size_t len, iccoa_pb_sensor_gps_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1:  PB_READ_DOUBLE(&r, wt, msg->altitude); break;
            case 2:  PB_READ_DOUBLE(&r, wt, msg->latitude); break;
            case 3:  PB_READ_DOUBLE(&r, wt, msg->longitude); break;
            case 4:  PB_READ_VARINT_U32(&r, wt, msg->antenna_state); break;
            case 5:  PB_READ_VARINT_U32(&r, wt, msg->pdop); break;
            case 6:  PB_READ_VARINT_U32(&r, wt, msg->speed); break;
            case 7:  PB_READ_VARINT_U32(&r, wt, msg->heading); break;
            case 8:  PB_READ_VARINT_U32(&r, wt, msg->sats_used); break;
            case 9:  PB_READ_VARINT_U32(&r, wt, msg->sats_visible); break;
            case 10: PB_READ_VARINT_U64(&r, wt, msg->timestamp); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_sensor_lights(const iccoa_pb_sensor_lights_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bool(&w, 1, msg->low_beam_on);
    iccoa_pb_w_bool(&w, 2, msg->high_beam_on);
    iccoa_pb_w_bool(&w, 3, msg->clearance_lamp_on);
    iccoa_pb_w_bool(&w, 4, msg->backup_lamp_on);
    iccoa_pb_w_bool(&w, 5, msg->stop_lamp_on);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_sensor_lights(const uint8_t *data, size_t len, iccoa_pb_sensor_lights_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_BOOL(&r, wt, msg->low_beam_on); break;
            case 2: PB_READ_VARINT_BOOL(&r, wt, msg->high_beam_on); break;
            case 3: PB_READ_VARINT_BOOL(&r, wt, msg->clearance_lamp_on); break;
            case 4: PB_READ_VARINT_BOOL(&r, wt, msg->backup_lamp_on); break;
            case 5: PB_READ_VARINT_BOOL(&r, wt, msg->stop_lamp_on); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_sensor_gear_info(const iccoa_pb_sensor_gear_info_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_int32(&w, 1, msg->gear);
    iccoa_pb_w_uint32(&w, 2, msg->speed);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_sensor_gear_info(const uint8_t *data, size_t len, iccoa_pb_sensor_gear_info_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_VARINT_I32(&r, wt, msg->gear); break;
            case 2: PB_READ_VARINT_U32(&r, wt, msg->speed); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

int iccoa_pb_encode_sensor_light(const iccoa_pb_sensor_light_t *msg, uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_double(&w, 1, msg->max_lux);
    iccoa_pb_w_double(&w, 2, msg->min_lux);
    iccoa_pb_w_double(&w, 3, msg->current_lux);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_sensor_light(const uint8_t *data, size_t len, iccoa_pb_sensor_light_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1: PB_READ_DOUBLE(&r, wt, msg->max_lux); break;
            case 2: PB_READ_DOUBLE(&r, wt, msg->min_lux); break;
            case 3: PB_READ_DOUBLE(&r, wt, msg->current_lux); break;
            default: rc = iccoa_pb_r_skip(&r, wt); if (rc != ICCOA_OK) return rc; break;
        }
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 7. CERT Messages (cat = 6, port = 57249)
 * ============================================================================ */

int iccoa_pb_encode_car_certificate(const iccoa_pb_car_certificate_t *msg,
                                    uint8_t *out, size_t cap, size_t *out_len) {
    if (!msg || (!out && cap > 0)) return ICCOA_ERR_INVAL;
    iccoa_pb_writer_t w;
    iccoa_pb_w_init(&w, out, cap);
    iccoa_pb_w_bytes(&w, 1, msg->content, msg->content_len);
    return pb_finish_write(&w, out_len);
}

int iccoa_pb_decode_car_certificate(const uint8_t *data, size_t len,
                                    iccoa_pb_car_certificate_t *msg) {
    if (!msg || (!data && len > 0)) return ICCOA_ERR_INVAL;
    memset(msg, 0, sizeof(*msg));
    iccoa_pb_reader_t r;
    iccoa_pb_r_init(&r, data, len);
    while (!iccoa_pb_r_eof(&r)) {
        uint32_t fn = 0; uint8_t wt = 0;
        int rc = iccoa_pb_r_tag(&r, &fn, &wt);
        if (rc != ICCOA_OK) return rc;
        switch (fn) {
            case 1:
                PB_EXPECT_WT(wt, ICCOA_PB_WT_LEN);
                rc = iccoa_pb_r_bytes(&r, &msg->content, &msg->content_len);
                if (rc != ICCOA_OK) return rc;
                break;
            default:
                rc = iccoa_pb_r_skip(&r, wt);
                if (rc != ICCOA_OK) return rc;
                break;
        }
    }
    return ICCOA_OK;
}
