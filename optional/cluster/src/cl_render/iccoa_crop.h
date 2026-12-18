/*
 * iccoa_crop.h — 途锐 CR7 长条仪表 HiCar / ICCOA 双态渲染（去 Dock + App 全宽拉伸 / 桌面 1:1 居中毛玻璃）、
 *                多品牌归一化裁剪、160x64 自动分屏/桌面探测、96x48 光学毛玻璃模糊与 1 秒 INI 热加载模块
 *
 * 设计约束：
 *   - 100% 分辨率无关：所有 ROI 与锚点均采用归一化坐标 (0..1)，同时支持像素级 crop_left_px 精准去左 Dock；
 *   - 零破坏旧配置：ICCOA 继续读取 /tmp/iccoa_crop.conf -> /mnt/app/eso/bin/apps/cluster/iccoa_crop.conf，
 *     HiCar 优先读取 /tmp/hicar_crop.conf -> /mnt/app/eso/bin/apps/touareg_hicar/hicar_crop.conf ->
 *     /mnt/app/eso/bin/apps/cluster/hicar_crop.conf，缺省新字段一律自动填默认值；
 *   - 零外部新依赖：不引入官方 cl_render 未定义动态符号之外的任何 libc/libm 函数（0 libm 调用）。
 */
#ifndef ICCOA_CROP_H
#define ICCOA_CROP_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CL_SRC_CARPLAY
#define CL_SRC_CARPLAY 1
#endif
#ifndef CL_SRC_ICCOA
#define CL_SRC_ICCOA   2
#endif
#ifndef CL_SRC_HICAR
#define CL_SRC_HICAR   3
#endif

/* 统一 brand_id 映射（0..7 对齐 ICCOA SHM V2；8=huawei 用于 HiCar 与 [huawei] 预设） */
enum {
    ICCOA_BRAND_GENERIC    = 0,
    ICCOA_BRAND_SAMSUNG    = 1,
    ICCOA_BRAND_XIAOMI     = 2,
    ICCOA_BRAND_OPPO       = 3,
    ICCOA_BRAND_VIVO       = 4,
    ICCOA_BRAND_HONOR      = 5,
    ICCOA_BRAND_MEIZU      = 6,
    ICCOA_BRAND_FULLSCREEN = 7,
    ICCOA_BRAND_HUAWEI     = 8,
    ICCOA_BRAND_COUNT      = 9
};

/* 适配模式（oem_dial=默认原车双表盘居中去 Dock 微拉伸；stretch_fill=全屏自适应拉伸铺满） */
enum {
    ICCOA_MODE_AUTO           = 0, /* roi_ar >= auto_fill_min_ar -> safe_fill, 否则 stretch_fill（始终铺满全屏） */
    ICCOA_MODE_ASPECT_FILL    = 1, /* safe_fill：从 safe_top_px 起全宽铺满 + 锚点映射 + 0% 畸变（裁上下） */
    ICCOA_MODE_CENTER_FEATHER = 2, /* 温和垂直裁边 + 居中宽幅 + 左右柔黑羽化 + 0% 畸变 */
    ICCOA_MODE_SAFE_FIT       = 3, /* 兼容旧版：严格位于 safe_top..win_h-safe_bot 内等比居中卡片 + 0% 畸变 */
    ICCOA_MODE_STRETCH_FILL   = 4, /* 全屏自动拉伸：去左 Dock 后按仪表可视尺寸铺满全屏，stretch_max_ratio 智能防过扁 */
    ICCOA_MODE_OEM_DIAL       = 5  /* 原车双表盘居中：去左 Dock，左右留出 safe_left_px/safe_right_px 给原车仪表，轻微拉伸居中 */
};

/* 布局来源选择 */
enum {
    ICCOA_LAYOUT_AUTO       = 0, /* 根据 160x64 VIC 探针自动识别全屏/分屏 */
    ICCOA_LAYOUT_FULLSCREEN = 1, /* 强制使用单应用全屏 ROI */
    ICCOA_LAYOUT_SPLIT      = 2  /* 强制使用中控分屏地图卡片 ROI */
};

/* 双态显示模式（cluster v1.8：桌面 1:1 居中毛玻璃防拉扁 / 软件全宽拉伸） */
enum {
    ICCOA_DUAL_AUTO           = 0, /* 默认：160x64 探针自动区分桌面与软件 */
    ICCOA_DUAL_ALWAYS_APP     = 1, /* 强制全宽拉伸（App 态） */
    ICCOA_DUAL_ALWAYS_DESKTOP = 2  /* 强制 1:1 居中毛玻璃（桌面态） */
};

/* 桌面态背景延展风格 */
enum {
    ICCOA_BG_BLUR_FILL = 0, /* 默认：96x48 光学毛玻璃背景全宽铺底 + 56px Alpha 羽化融合 */
    ICCOA_BG_BLACK     = 1  /* 纯黑左右留边 */
};

/* 桌面自动探测范围 */
enum {
    ICCOA_SCOPE_ICON_ONLY      = 0, /* 默认：仅纯图标网格桌面切 1:1 居中毛玻璃，地图与音乐卡片全宽铺满 */
    ICCOA_SCOPE_ICON_AND_CARDS = 1  /* 纯图标桌面 + 分屏卡片式首页均切居中毛玻璃 */
};

/* 自动分屏/全屏滞回防抖帧数（30fps 下约 0.67s，防切图闪烁） */
#define ICCOA_SPLIT_HYST_FRAMES   20

/* 桌面双态探测器参数（10Hz 抽样：0.4s 干脆展开 App / 0.8s 防抖收回桌面） */
#define ICCOA_DESKTOP_SAMPLE_MS   95u
#define ICCOA_DESKTOP_EXPAND_HITS 4
#define ICCOA_DESKTOP_SHRINK_HITS 8
#define ICCOA_DESKTOP_MOTION_TH   5.0f
#define ICCOA_MOTION_W            40
#define ICCOA_MOTION_H            16

/* 光学毛玻璃背景小纹理尺寸（96x48 RGBA = 18KB，0 FBO，0 新增 GL 符号） */
#define ICCOA_AMBIENT_W           96
#define ICCOA_AMBIENT_H           48

/* 归一化安全内容框与自车锚点 */
typedef struct {
    float left;         /* 0.0..0.48 */
    float top;          /* 0.0..0.48 */
    float right;        /* 0.0..0.48 */
    float bottom;       /* 0.0..0.48 */
    float src_ax;       /* ROI 内自车 X 锚点 (默认 0.500) */
    float src_ay;       /* ROI 内自车 Y 锚点 (三星实测 0.689, 其余 0.680) */
    float zoom;         /* 缩放微调倍率 (默认 1.00) */
    int   crop_left_px; /* >0 时优先于 left：roi_left = crop_left_px / src_w (HiCar [huawei]=136, ICCOA [generic]=138) */
} iccoa_roi_t;

typedef struct {
    const char *name;
    iccoa_roi_t full;   /* 单应用/桌面全屏 ROI（仅去左 Dock） */
    iccoa_roi_t split;  /* 中控桌面分屏卡片 ROI（去左 Dock + 右侧时钟/音乐卡片 + 上下圆角边距） */
} iccoa_brand_profile_t;

typedef struct {
    int   source_type;          /* CL_SRC_ICCOA (2) 或 CL_SRC_HICAR (3) */
    int   mode;                 /* ICCOA_MODE_* (默认 ICCOA_MODE_STRETCH_FILL) */
    int   layout;               /* ICCOA_LAYOUT_* (默认 ICCOA_LAYOUT_FULLSCREEN) */
    int   auto_split_detect;    /* 1=启用自动分屏探测, 0=禁用 (默认 0) */
    float auto_fill_min_ar;     /* 默认 1.75 */
    float dst_anchor_x;         /* 默认 0.500 (x=960/1920) */
    float dst_anchor_y;         /* 默认 480/639 ≈ 0.751174 */
    int   safe_top_px;          /* 默认 84 (范围 0..200，避开途锐 FPK 顶部 82px 黑条 + 2px 灰底边线；0=整窗全高) */
    int   safe_bottom_px;       /* 默认 0 (范围 0..120) */
    int   safe_left_px;         /* 默认 400 (范围 0..700，仅 oem_dial 生效：左侧留给原车数字表盘宽度) */
    int   safe_right_px;        /* 默认 400 (范围 0..700，仅 oem_dial 生效：右侧留给原车数字表盘宽度) */
    float fit_max_stretch;      /* 默认 1.00f (范围 1.00..1.25，仅 safe_fit 生效) */
    float oem_max_stretch;      /* 默认 1.15f (范围 1.00..1.35，仅 oem_dial 生效：原车双表盘中间窗最大轻微拉伸比) */
    float stretch_max_ratio;    /* 默认 1.80f (0=不限纯全幅拉伸，1.00..4.00=stretch_fill 最大允许宽高拉伸比) */
    float card_radius_px;       /* 默认 0.0f (范围 0.0..32.0，仅 safe_fit 生效) */
    int   keep_dock;            /* 默认 0 (0=去左 Dock，1=保留完整含左 Dock 画面) */
    int   crop_left_px;         /* [global] 全局去左 Dock 像素覆写：0=跟随品牌预设，>0=强制覆盖 crop_left_px / src_w */
    float feather_px;           /* 默认 0.0 (仅 center_feather 生效) */
    float feather_v_trim;       /* 默认 0.14 */
    int   force_brand;          /* -1=自动随 SHM brand_id, 0..8=强制指定品牌 */

    /* cluster v1.8 双态引擎配置项（旧 iccoa_crop.conf 缺省时全部自动填默认值） */
    int   dual_state_mode;      /* ICCOA_DUAL_* (默认 ICCOA_DUAL_AUTO) */
    int   desktop_bg_style;     /* ICCOA_BG_* (默认 ICCOA_BG_BLUR_FILL) */
    float desktop_feather_px;   /* 默认 56.0f (范围 0..200，桌面态前景边缘 Alpha 羽化宽度) */
    int   transition_ms;        /* 默认 300 (范围 0..2000，双态切换缓动时长) */
    int   desktop_detect_scope; /* ICCOA_SCOPE_* (默认 ICCOA_SCOPE_ICON_ONLY) */
    float desktop_bg_darken;    /* 默认 0.22f (范围 0.0..0.85，毛玻璃铺底柔暗系数) */
    float desktop_bg_zoom;      /* 默认 1.08f (范围 1.00..1.40，毛玻璃背景微放大避边角阴影) */

    iccoa_brand_profile_t profiles[ICCOA_BRAND_COUNT];

    /* 1 秒热加载状态 */
    uint64_t last_poll_ms;
    int      active_path_idx; /* -1=内置默认, >=0 命中配置路径索引 */
    int64_t  last_mtime;
    int64_t  last_size;
    uint32_t reload_gen;
} iccoa_crop_config_t;

/* GPU / 经典 Blit 裁剪输出结果 */
typedef struct {
    /* GLSL uniform vec4 u_crop = (u0, v0, du, dv) */
    float u0, v0, du, dv;
    /* 目标绘制矩形（像素坐标，窗口 1920x639 内） */
    float dst_x, dst_y, dst_w, dst_h;
    /* GLSL uniform vec4 u_feather = (alpha_mode, 1.0, feather_uv, darken) */
    float feather[4];
    /* 抗锯齿圆角与实效缩放系数 */
    float radius_px;    /* 抗锯齿圆角半径 (px)，仅 safe_fit 生效，其余模式为 0 */
    float scale_x;      /* 实际水平缩放系数 dst_w / sample_w */
    float scale_y;      /* 实际垂直缩放系数 dst_h / sample_h */
    /* 诊断元数据 */
    int   eff_mode;     /* 实际落地的 ICCOA_MODE_* */
    int   eff_split;    /* 0=全屏 ROI, 1=分屏 ROI */
    int   eff_brand;    /* 实际生效 brand_id (0..8) */
    float scale;        /* 基准垂直缩放系数 S */
    float roi_ar;       /* 当前激活 ROI 宽高比 */
    float sample_w;     /* 源采样宽 (px) */
    float sample_h;     /* 源采样高 (px) */
    float car_dst_x;    /* 自车锚点最终落在目标窗口的 X (px) */
    float car_dst_y;    /* 自车锚点最终落在目标窗口的 Y (px) */
} iccoa_crop_result_t;

/* 双态融合计算结果（t=0 App 全宽 <-> t=1 桌面 1:1 居中毛玻璃，带 300ms smoothstep 缓动） */
typedef struct {
    iccoa_crop_result_t fg; /* 当前帧前景几何、UV 与 Alpha 羽化参数 */
    float bg_x, bg_y, bg_w, bg_h;
    float bg_u0, bg_v0, bg_du, bg_dv;
    float bg_alpha;         /* 0..1 (= ease) */
    float bg_darken;        /* 毛玻璃压暗系数 (默认 0.22) */
    float dock_crop_ratio;  /* 供 96x48 毛玻璃模糊去 Dock 的左裁比例 */
    float ease;             /* smoothstep(t) = t*t*(3-2*t) */
    int   draw_bg;          /* 1=渲染 Pass1 毛玻璃铺底；0=e<0.005 稳态 App 或 black 底彻底跳过 */
    int   use_alpha_feather;/* 1=fg 启用 Alpha 羽化混合 */
} iccoa_dual_state_result_t;

/* 经典 capture=h264 兜底整数 Blit 矩形（源 YV12 强制偶数对齐） */
typedef struct {
    int sx, sy, sw, sh;
    int dx, dy, dw, dh;
    int need_clear_black;
} iccoa_blit_rects_t;

/* 160x64 自动分屏/全屏探测器状态（含 20 帧滞回防抖） */
typedef struct {
    int      is_split;       /* 稳定输出：0=fullscreen, 1=split */
    int      streak;         /* 连续相反投票帧数 */
    int      last_vote;      /* 最近一帧原始投票 */
    int      last_seam_x;    /* 最近命中的缝隙列索引 */
    float    last_vgrad;     /* 诊断：命中列纵向相邻均值梯度 */
    float    last_bg_dist;   /* 诊断：命中列与顶/底留白色差 */
    float    last_lr_min;    /* 诊断：min(l_diff, r_diff) */
    uint32_t frames;         /* 累计处理帧数 */
} iccoa_split_detector_t;

/* 160x64 超轻量桌面/软件双态探测器（<0.12ms，10Hz 抽样，0.4s 展开 / 0.8s 收回，0.5s 运动抑制） */
typedef struct {
    int      is_desktop;        /* 稳定输出：0=APP(全宽), 1=DESKTOP(1:1 居中毛玻璃) */
    int      streak;            /* 连续相反采样计数 */
    int      last_raw_vote;     /* 最近一次 10Hz 原始投票 (0/1) */
    int      last_icon_vote;    /* 图标网格判据原始命中 */
    int      last_card_vote;    /* 卡片竖缝判据原始命中 */
    int      last_motion_sup;   /* 1=因 MAD > 5.0 运动抑制 */
    int      last_blobs;        /* 诊断：垂直孤立图标列团块数 */
    int      last_corridors;    /* 诊断：水平壁纸走廊数 */
    float    last_bg_ratio;     /* 诊断：壁纸露出占比 */
    float    last_perim_smooth; /* 诊断：外围壁纸连续度 */
    float    last_motion_mad;   /* 诊断：0.5s 帧间运动 MAD */
    uint64_t last_sample_ms;    /* 上次 10Hz 抽样时间戳 */
    uint32_t samples;           /* 累计 10Hz 采样次数 */
    uint8_t  snap[2][ICCOA_MOTION_W * ICCOA_MOTION_H];
    uint64_t snap_ms[2];
    int      snap_valid[2];
    int      snap_cur;
    iccoa_split_detector_t card_det;
} iccoa_desktop_detector_t;

/* 初始化为 9 套内置品牌默认预设（含 [huawei]） */
void iccoa_crop_config_init(iccoa_crop_config_t *cfg);
void iccoa_crop_config_init_for_source(iccoa_crop_config_t *cfg, int source_type);

/* 源协议 brand_id 映射（HiCar SHM brand_id=1->huawei, 2->honor, 7->fullscreen；ICCOA 0..7 原样映射） */
int iccoa_map_source_brand(int source_type, int raw_brand_id);

/* 品牌/模式/双态名称辅助 */
const char *iccoa_brand_name(int brand_id);
int iccoa_brand_from_name(const char *name);
const char *iccoa_mode_name(int mode);
const char *iccoa_dual_mode_name(int dual_mode);
const char *iccoa_bg_style_name(int bg_style);
const char *iccoa_detect_scope_name(int scope);

/* 解析指定路径 INI 配置文件（先恢复默认再叠加覆盖；成功返回 0，打开失败返回 -1） */
int iccoa_crop_load_file(iccoa_crop_config_t *cfg, const char *path);

/* 从内存文本解析 INI 配置（不重置默认，供单测或内部复用；成功返回 0） */
int iccoa_crop_parse_ini_text(iccoa_crop_config_t *cfg, const char *text);

/* 1 秒热加载：
 * - CL_SRC_ICCOA: /tmp/iccoa_crop.conf -> /mnt/app/eso/bin/apps/cluster/iccoa_crop.conf
 * - CL_SRC_HICAR: /tmp/hicar_crop.conf -> /mnt/app/eso/bin/apps/touareg_hicar/hicar_crop.conf
 *                 -> /mnt/app/eso/bin/apps/cluster/hicar_crop.conf
 *                 -> /mnt/app/eso/bin/apps/cluster/iccoa_crop.conf
 * 若配置发生变化返回 1，否则返回 0。 */
int iccoa_crop_poll_config(iccoa_crop_config_t *cfg, uint64_t now_ms);
int iccoa_crop_poll_config_for_source(iccoa_crop_config_t *cfg, int source_type, uint64_t now_ms);

/* 计算任意分辨率 (src_w x src_h) -> (win_w x win_h) 的裁剪与全屏自动拉伸适配结果（App 态） */
void iccoa_crop_compute(const iccoa_crop_config_t *cfg,
                        int src_w, int src_h,
                        int win_w, int win_h,
                        int brand_id, int detected_split,
                        iccoa_crop_result_t *out);

/* 计算双态平滑插值几何（t=0 App 态全宽 <-> t=1 桌面态 1:1 严格等比居中 + 56px Alpha 羽化） */
void iccoa_dual_state_compute(const iccoa_crop_config_t *cfg,
                              int src_w, int src_h,
                              int win_w, int win_h,
                              int brand_id, int detected_split,
                              float dual_t,
                              iccoa_dual_state_result_t *out);

/* 将 iccoa_crop_result_t 转换为经典 screen_blit 整数矩形（YV12 源强制偶数对齐） */
void iccoa_crop_to_blit_rects(const iccoa_crop_result_t *res,
                              int src_w, int src_h,
                              int win_w, int win_h,
                              iccoa_blit_rects_t *out);

/* 自动分屏/全屏探测器初始化与帧更新（支持 RGB565 与 QNX BGRX8888 两种 160x64 探针缓冲） */
void iccoa_split_detector_init(iccoa_split_detector_t *det);

int iccoa_split_detect_rgb565(iccoa_split_detector_t *det,
                              const iccoa_crop_config_t *cfg,
                              const uint16_t *rgb565, int w, int h, int stride_px,
                              int brand_id);

int iccoa_split_detect_bgrx8888(iccoa_split_detector_t *det,
                                const iccoa_crop_config_t *cfg,
                                const uint8_t *bgrx, int w, int h, int stride_bytes,
                                int brand_id);

/* 超轻量 160x64 桌面/软件双态探测器（10Hz 抽样，0.4s 展开 / 0.8s 收回，0.5s 帧间运动 MAD>5 抑制） */
void iccoa_desktop_detector_init(iccoa_desktop_detector_t *det);

int iccoa_desktop_detect_rgb565(iccoa_desktop_detector_t *det,
                                const iccoa_crop_config_t *cfg,
                                const uint16_t *rgb565, int w, int h, int stride_px,
                                int src_w, int brand_id,
                                uint64_t now_ms, int app_prior_hint);

int iccoa_desktop_detect_bgrx8888(iccoa_desktop_detector_t *det,
                                  const iccoa_crop_config_t *cfg,
                                  const uint8_t *bgrx, int w, int h, int stride_bytes,
                                  int src_w, int brand_id,
                                  uint64_t now_ms, int app_prior_hint);

/* 桌面态方向盘 ▲/▼ 键一键切换（仅 is_desktop!=0 时在 oem_dial <-> stretch_fill 间切换；App 态返回 0 防误触） */
int iccoa_wheel_toggle_layout(int is_desktop, int *io_mode);

/* 持久化用户偏好的仪表布局模式（/mnt/persist_new/vw_iccoa/cluster_layout.state） */
#define ICCOA_LAYOUT_PREF_PATH     "/mnt/persist_new/vw_iccoa/cluster_layout.state"
#define ICCOA_LAYOUT_PREF_FALLBACK "/mnt/persist_new/cluster_layout.state"
int iccoa_layout_pref_load(const char *path, int *out_mode);
int iccoa_layout_pref_save(const char *path, int mode);

/* 96x48 光学毛玻璃背景生成器：去左 Dock 下采样 + 2 遍定点可分离滑窗盒式模糊 (r=6,4)，0 FBO，<0.18ms */
void iccoa_blur_ambient_bgrx8888(const uint8_t *bgrx, int w, int h, int stride_bytes,
                                 float crop_left_ratio,
                                 uint8_t *out_rgba_96x48);

void iccoa_blur_ambient_rgb565(const uint16_t *rgb565, int w, int h, int stride_px,
                               float crop_left_ratio,
                               uint8_t *out_rgba_96x48);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_CROP_H */
