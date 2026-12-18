/*
 * Copyright (c) 2026 fifthBro
 * https://fifthbro.github.io
 *
 * Licensed under CC BY-NC-SA 4.0
 * https://creativecommons.org/licenses/by-nc-sa/4.0/
 * NOT FOR COMMERCIAL USE
 */

/*
 * Shared memory ring buffer for cluster H.264 stream.
 * Writer: aa_navimg_hook.so (in gal process)
 * Reader: aa_cluster_decoder (separate process)
 */
#ifndef CLUSTER_H264_SHM_H
#define CLUSTER_H264_SHM_H

#include <stddef.h>
#include <stdint.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

#define CLUSTER_SHM_NAME        "/cluster_h264_shm"
#define CLUSTER_SHM_MAGIC       0x48323634u  /* "H264" */
#define CLUSTER_RING_SIZE       (2 * 1024 * 1024) /* 2MB ring buffer */
#define CLUSTER_SHM_BASE_SIZE   (16u + (uint32_t)CLUSTER_RING_SIZE)
#define CLUSTER_SHM_V2_SIZE     (CLUSTER_SHM_BASE_SIZE + 16u) /* 2,097,184 B */

/* flags 位定义：
 *   bit 0     = 流活跃 (ACTIVE)
 *   bit 1     = 尾部 V2 扩展区有效 (EXT_V2)
 *   bits 2..3 = 源协议类型 (0=LEGACY/CarPlay, 1=CARPLAY, 2=ICCOA, 3=HICAR)
 *   bits 8..31= 24-bit 逐包/保活心跳计数 */
#define CLUSTER_SHM_FLAG_ACTIVE 1u
#define CLUSTER_SHM_FLAG_EXT_V2 2u
#define CLUSTER_SHM_EXT_MAGIC   0x53455132u  /* "SEQ2" */

#define CLUSTER_SHM_SRC_SHIFT   2u
#define CLUSTER_SHM_SRC_MASK    (3u << CLUSTER_SHM_SRC_SHIFT)
#define CLUSTER_SHM_SRC_LEGACY  0u
#define CLUSTER_SHM_SRC_CARPLAY 1u
#define CLUSTER_SHM_SRC_ICCOA   2u
#define CLUSTER_SHM_SRC_HICAR   3u
#define CLUSTER_SHM_SRC_CAST    3u  /* 向后兼容别名 */

/* V2 尾部 reserved[0] 防伪签名：高 16 位 "IC" (0x4943) / "HC" (0x4843)，次 8 位 brand_id，低 8 位源类型 */
#define CLUSTER_EXT_META_MAGIC       0x49430000u  /* "IC" (ICCOA) */
#define CLUSTER_EXT_META_MAGIC_ICCOA 0x49430000u  /* "IC" */
#define CLUSTER_EXT_META_MAGIC_HICAR 0x48430000u  /* "HC" (HiCar) */
#define CLUSTER_EXT_META_MASK        0xFFFF0000u

/* 读端逻辑源判定结果（兼容原版 cl_probe.so 零改动：除严格通过 ICCOA/HiCar 防伪与存活校验外，一律走 CarPlay） */
#define CL_SRC_CARPLAY          1
#define CL_SRC_ICCOA            2
#define CL_SRC_HICAR            3
#define CL_SRC_IS_MIRROR(s)     ((s) == CL_SRC_ICCOA || (s) == CL_SRC_HICAR)

static inline const char *cluster_src_name(int src) {
    if (src == CL_SRC_HICAR) return "HICAR";
    if (src == CL_SRC_ICCOA) return "ICCOA";
    return "CARPLAY";
}

/* 基础布局（旧版 16+2MB SHM 精确尺寸；读端兼容旧 cl_probe 混装时仅映射并按此类型访问，零 UB） */
typedef struct {
    volatile uint32_t magic;
    volatile uint32_t write_pos;   /* writer increments, wraps at CLUSTER_RING_SIZE */
    volatile uint32_t total_bytes; /* total bytes written (monotonic) */
    volatile uint32_t flags;       /* bit 0: active; bit 1: EXT_V2 tail; bits 8..31: packet heartbeat */
    uint8_t ring[CLUSTER_RING_SIZE];
} cluster_h264_shm_base_t;

/* V2 尾部扩展区（紧随 2MB ring 之后，旧版 reader/writer 不映射不触及，100% ABI 向后兼容）：
 * 写端在 memcpy 入环前先原子写入 write_begin = total_bytes + n，读端 memcpy 后校验
 * (uint32_t)(write_begin - last_total) > CLUSTER_RING_SIZE - 4096u，彻底消灭写入中覆盖逃逸。 */
typedef struct {
    volatile uint32_t ext_magic;
    volatile uint32_t write_begin;
    volatile uint32_t reserved[2];
} cluster_h264_shm_ext_t;

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t write_pos;   /* writer increments, wraps at CLUSTER_RING_SIZE */
    volatile uint32_t total_bytes; /* total bytes written (monotonic) */
    volatile uint32_t flags;       /* bit 0: active; bit 1: EXT_V2 tail; bits 8..31: packet heartbeat */
    uint8_t ring[CLUSTER_RING_SIZE];
    volatile uint32_t ext_magic;
    volatile uint32_t write_begin;
    volatile uint32_t reserved[2];
} cluster_h264_shm_t;

typedef char cluster_shm_ring_offset_chk[(offsetof(cluster_h264_shm_t, ring) == 16u) ? 1 : -1];
typedef char cluster_shm_base_size_chk[(sizeof(cluster_h264_shm_base_t) == CLUSTER_SHM_BASE_SIZE) ? 1 : -1];
typedef char cluster_shm_v2_size_chk[(sizeof(cluster_h264_shm_t) == CLUSTER_SHM_V2_SIZE) ? 1 : -1];
typedef char cluster_shm_ext_offset_chk[(offsetof(cluster_h264_shm_t, ext_magic) == CLUSTER_SHM_BASE_SIZE) ? 1 : -1];
typedef char cluster_shm_wb_offset_chk[(offsetof(cluster_h264_shm_t, write_begin) == CLUSTER_SHM_BASE_SIZE + offsetof(cluster_h264_shm_ext_t, write_begin)) ? 1 : -1];

typedef int (*cluster_pid_alive_fn)(uint32_t pid);

typedef struct {
    int      source;      /* CL_SRC_CARPLAY / CL_SRC_ICCOA / CL_SRC_HICAR */
    uint8_t  brand_id;    /* 写端透传 brand_id，非镜像源时为 0 */
    uint32_t writer_pid;  /* 写端 PID，非 ICCOA/HiCar 时为 0 */
    int      iccoa_dead;  /* 1=携带合法 ICCOA V2 签名但 writer_pid 已退出（向后兼容保留） */
    int      writer_dead; /* 1=携带合法 ICCOA 或 HiCar V2 签名但 writer_pid 已退出（供 clusterd 500ms 崩溃回收） */
    int      dead_source; /* writer_dead==1 时标明亡故源：CL_SRC_ICCOA 或 CL_SRC_HICAR，否则 0 */
} cluster_shm_meta_t;

/* 实时计算当前 SHM 未读积压字节数（单调 32 位无符号差，兼容回绕），供解码端背压护栏实时查询 */
static inline uint32_t cluster_shm_backlog_bytes(const cluster_h264_shm_base_t *shm, uint32_t last_total) {
    if (!shm) return 0u;
    return (uint32_t)(shm->total_bytes - last_total);
}

/* 读环 memcpy 后的覆盖检测：
 * - 新版 cl_probe（shm_ext 非空且 ext_magic + EXT_V2 均有效）：核验写前宣告 write_begin，100% 捕获大 IDR 写中绕回；
 * - 旧版 cl_probe 混装（shm_ext 为空或无 EXT_V2）：自动退回 512KB 保守警戒带，绝不越界访问尾部扩展区。 */
static inline int cluster_shm_check_mid_overrun(const cluster_h264_shm_base_t *shm,
                                                const cluster_h264_shm_ext_t *shm_ext,
                                                uint32_t last_total) {
    if (!shm) return 0;
    if (shm_ext && shm_ext->ext_magic == CLUSTER_SHM_EXT_MAGIC &&
        (shm->flags & CLUSTER_SHM_FLAG_EXT_V2)) {
        return ((uint32_t)(shm_ext->write_begin - last_total) > CLUSTER_RING_SIZE - 4096u) ? 1 : 0;
    }
    return ((uint32_t)(shm->total_bytes - last_total) > CLUSTER_RING_SIZE - 524288u) ? 1 : 0;
}

/* SHM V2 三源（CarPlay / ICCOA / HiCar）严格防伪解析（零改动原版 cl_probe.so 兼容）：
 * 仅当：
 *   1. shm 魔数 == "H264" 且 V2 扩展区有效 (shm_ext != NULL && ext_magic == "SEQ2" && (flags & EXT_V2))
 *   2. 源位 + 扩展签名严格成对匹配：
 *      - ICCOA: src_bits == 2 && (meta0 & 0xFFFF0000) == 0x49430000 ("IC") && (low_src == 0 || low_src == 2)
 *      - HICAR: src_bits == 3 && (meta0 & 0xFFFF0000) == 0x48430000 ("HC") && (low_src == 0 || low_src == 3)
 *   3. ext->reserved[1] > 1 且 pid_alive_fn(ext->reserved[1]) != 0 (POSIX: kill(pid, 0) == 0)
 * 全部满足时，判定为 CL_SRC_ICCOA / CL_SRC_HICAR；否则一律返回 CL_SRC_CARPLAY。 */
static inline void cluster_shm_parse_meta_ex(const cluster_h264_shm_base_t *shm,
                                             const cluster_h264_shm_ext_t *shm_ext,
                                             cluster_pid_alive_fn pid_alive_fn,
                                             cluster_shm_meta_t *out) {
    if (!out) return;
    out->source = CL_SRC_CARPLAY;
    out->brand_id = 0u;
    out->writer_pid = 0u;
    out->iccoa_dead = 0;
    out->writer_dead = 0;
    out->dead_source = 0;

    if (!shm || !shm_ext) return;
    if (shm->magic != CLUSTER_SHM_MAGIC) return;

    uint32_t flags = shm->flags;
    if (!(flags & CLUSTER_SHM_FLAG_EXT_V2)) return;
    if (shm_ext->ext_magic != CLUSTER_SHM_EXT_MAGIC) return;

    uint32_t src_bits = (flags & CLUSTER_SHM_SRC_MASK) >> CLUSTER_SHM_SRC_SHIFT;
    uint32_t meta0 = shm_ext->reserved[0];
    uint32_t meta_magic = meta0 & CLUSTER_EXT_META_MASK;
    uint32_t low_src = meta0 & 0xFFu;

    int matched_src = 0;
    if (src_bits == CLUSTER_SHM_SRC_ICCOA &&
        meta_magic == CLUSTER_EXT_META_MAGIC_ICCOA &&
        (low_src == 0u || low_src == CLUSTER_SHM_SRC_ICCOA)) {
        matched_src = CL_SRC_ICCOA;
    } else if (src_bits == CLUSTER_SHM_SRC_HICAR &&
               meta_magic == CLUSTER_EXT_META_MAGIC_HICAR &&
               (low_src == 0u || low_src == CLUSTER_SHM_SRC_HICAR)) {
        matched_src = CL_SRC_HICAR;
    } else {
        return;
    }

    uint32_t pid = shm_ext->reserved[1];
    if (pid > 1u && pid_alive_fn && pid_alive_fn(pid)) {
        out->source = matched_src;
        out->brand_id = (uint8_t)((meta0 >> 8) & 0xFFu);
        out->writer_pid = pid;
        out->iccoa_dead = 0;
        out->writer_dead = 0;
        out->dead_source = 0;
    } else if (pid > 1u) {
        /* 签名与标志位均明确属于 ICCOA/HiCar，但写端 PID 已不存在 -> 标记 writer_dead 供 clusterd 立即回收 ACTIVE 位 */
        out->writer_pid = pid;
        out->iccoa_dead = (matched_src == CL_SRC_ICCOA) ? 1 : 0;
        out->writer_dead = 1;
        out->dead_source = matched_src;
    }
}

#ifndef _WIN32
static inline int cluster_shm_posix_pid_alive(uint32_t pid) {
    if (pid <= 1u) return 0;
    return (kill((pid_t)pid, 0) == 0) ? 1 : 0;
}

static inline void cluster_shm_parse_meta(const cluster_h264_shm_base_t *shm,
                                          const cluster_h264_shm_ext_t *shm_ext,
                                          cluster_shm_meta_t *out) {
    cluster_shm_parse_meta_ex(shm, shm_ext, cluster_shm_posix_pid_alive, out);
}
#endif

#endif
