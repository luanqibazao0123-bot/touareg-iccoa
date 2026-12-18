/*
 * test_iccoa_crop.c — cluster_v17/v19 宿主机全量单元测试与全屏自动拉伸/分屏探测回归测试
 *
 * 覆盖清单：
 *   1. stretch_fill（v1.9 新默认）全场景长条仪表全屏自动拉伸断言：
 *      - 三星 S26U 1664x736（单开高德/桌面/汽水音乐/网易云/电话）-> 严格铺满 (0,84) 1920x555，
 *        去左 Dock、dv==1.0 (100% 垂直完整零切头切尾)、rad==0、feather==0、stretch_ratio≈1.67 <= 1.80；
 *      - 小米 1920x720 -> (0,84) 1920x555、dv==1.0、ratio≈1.42；
 *      - OPPO 1280x720 / vivo 1920x1080 -> (0,84) 1920x555 全屏铺满且 stretch_max_ratio=1.80 防过扁居中裁边；
 *      - stretch_max_ratio=0（纯全幅无裁切拉伸）、safe_top_px=0（1920x639 整窗铺满）、keep_dock=1、超宽源；
 *      - 分屏卡片 (layout=auto + auto_split_detect=1 + detected_split=1) 同样全屏铺满 (0,84) 1920x555 且车标对准 y=480；
 *      - 经典 capture=h264 整数 Blit 矩形转换（YV12 偶数对齐、清黑标志验证）；
 *   2. safe_fit（v1.8 兼容）全分辨率与 fit_max_stretch 边界验证；
 *   3. safe_fill / center_feather / auto 全部尊重 safe_top_px=84，且 auto 在窄源/分屏下走 stretch_fill 铺满全屏（不退居中窄框）；
 *   4. 8 品牌 Profile 映射与 INI 配置解析/覆盖/边界钳位（含真实默认 iccoa_crop.conf 与全部 mode 别名）；
 *   5. SHM V2 防伪解析与 CarPlay 零污染兼容（cl_probe.so 兼容、伪魔数/V1/非法PID/死亡PID 500ms 自愈）；
 *   6. 6 套 160x64 样本（实拍分屏、高德全屏、夜间分屏、夜间全屏、桌面应用列表、汽水音乐全屏）自动分屏探测零误报 + 20 帧滞回回归！
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "../src/cl_render/cluster_h264_shm.h"
#include "../src/cl_render/iccoa_crop.h"

static int g_pass = 0;
static int g_fail = 0;

#define EXPECT(cond, msg, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); } \
} while (0)

static double distortion_ratio(const iccoa_crop_result_t *r) {
    double sx = (double)r->dst_w / (double)r->sample_w;
    double sy = (double)r->dst_h / (double)r->sample_h;
    return fabs(sx / sy - 1.0);
}

static void check_uv_and_dst_bounds(const char *tag,
                                    const iccoa_crop_result_t *r,
                                    int win_w, int win_h) {
    EXPECT(r->u0 >= -1e-5f && r->v0 >= -1e-5f &&
           r->u0 + r->du <= 1.0001f && r->v0 + r->dv <= 1.0001f &&
           r->du > 0.01f && r->dv > 0.01f,
           "%s: uv out of [0,1]: (%.4f,%.4f,%.4f,%.4f)", tag, r->u0, r->v0, r->du, r->dv);
    EXPECT(r->dst_x >= -0.01f && r->dst_y >= -0.01f &&
           r->dst_x + r->dst_w <= (float)win_w + 0.05f &&
           r->dst_y + r->dst_h <= (float)win_h + 0.05f,
           "%s: dst rect out of bounds: (%.1f,%.1f,%.1f,%.1f)",
           tag, r->dst_x, r->dst_y, r->dst_w, r->dst_h);
    EXPECT(r->scale_x > 0.01f && r->scale_y > 0.01f,
           "%s: invalid scale (%.4f, %.4f)", tag, r->scale_x, r->scale_y);
}

static void check_zero_distortion_and_bounds(const char *tag,
                                             const iccoa_crop_result_t *r,
                                             int win_w, int win_h) {
    check_uv_and_dst_bounds(tag, r, win_w, win_h);
    double dist = distortion_ratio(r);
    EXPECT(dist < 1e-4, "%s: distortion %.6f%% != 0%% (sx=%.5f sy=%.5f)",
           tag, dist * 100.0, (double)r->dst_w / r->sample_w, (double)r->dst_h / r->sample_h);
    EXPECT(fabsf(r->scale_x - r->scale_y) < 1e-4f,
           "%s: scale_x=%.5f != scale_y=%.5f", tag, r->scale_x, r->scale_y);
}

/* ---- 测试 1：stretch_fill（v1.9 新默认）全屏自动拉伸全分辨率与单开/分屏场景验证 ---- */
static void test_stretch_fill_fullscreen_default(void) {
    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);

    /* 1a. 验证 C 内置默认配置 */
    EXPECT(cfg.mode == ICCOA_MODE_STRETCH_FILL, "default mode must be ICCOA_MODE_STRETCH_FILL");
    EXPECT(cfg.layout == ICCOA_LAYOUT_FULLSCREEN, "default layout must be ICCOA_LAYOUT_FULLSCREEN");
    EXPECT(cfg.auto_split_detect == 0, "default auto_split_detect must be 0");
    EXPECT(cfg.safe_top_px == 84, "default safe_top_px must be 84 (got %d)", cfg.safe_top_px);
    EXPECT(cfg.safe_bottom_px == 0, "default safe_bottom_px must be 0 (got %d)", cfg.safe_bottom_px);
    EXPECT(fabsf(cfg.stretch_max_ratio - 1.80f) < 1e-5f, "default stretch_max_ratio must be 1.80");
    EXPECT(fabsf(cfg.card_radius_px) < 1e-5f, "default card_radius_px must be 0");
    EXPECT(cfg.keep_dock == 0, "default keep_dock must be 0");
    EXPECT(strcmp(iccoa_mode_name(ICCOA_MODE_STRETCH_FILL), "stretch_fill") == 0, "mode_name stretch_fill");
    EXPECT(strcmp(iccoa_mode_name(ICCOA_MODE_SAFE_FIT), "safe_fit") == 0, "mode_name safe_fit");
    EXPECT(strcmp(iccoa_mode_name(ICCOA_MODE_ASPECT_FILL), "safe_fill") == 0, "mode_name safe_fill");

    iccoa_crop_result_t r;

    /* 1b. 三星 S26U 1664x736 单开任意 App（桌面/高德/百度/汽水音乐/网易云/电话）-> 全屏铺满 (0,84) 1920x555 + 100% 完整垂直 */
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_samsung_1664x736", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_STRETCH_FILL, "samsung default eff_mode==STRETCH_FILL");
    EXPECT(r.eff_split == 0, "samsung default eff_split==0");
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "samsung stretch_fill dst=(%.1f,%.1f,%.1f,%.1f) expected (0,84,1920,555)",
           r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.u0 - 0.0841f) < 1e-4f && fabsf(r.du - (1.0f - 0.0841f)) < 1e-4f,
           "samsung stretch_fill keeps exact left-dock crop: u0=%.4f du=%.4f", r.u0, r.du);
    EXPECT(fabsf(r.v0) < 1e-5f && fabsf(r.dv - 1.0f) < 1e-5f,
           "samsung stretch_fill keeps 100%% vertical (v0=%.5f dv=%.5f)", r.v0, r.dv);
    EXPECT(r.feather[2] == 0.0f && r.radius_px == 0.0f, "stretch_fill zero feather & zero radius");
    EXPECT(r.scale_x / r.scale_y > 1.65f && r.scale_x / r.scale_y <= 1.801f,
           "samsung stretch ratio=%.3f expected ~1.671 <= 1.80", r.scale_x / r.scale_y);

    /* 1c. 默认 layout=fullscreen 下即使传入 detected_split=1，也保持完整画面铺满全屏（不误切单开应用或分屏副卡） */
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 1, &r);
    EXPECT(r.eff_split == 0 && fabsf(r.dst_x) < 0.01f && fabsf(r.dst_w - 1920.0f) < 0.05f,
           "default stretch_fill ignores detected_split=1 and fills full width");

    /* 1d. 小米 1920x720 -> (0,84) 1920x555 且 100% 完整垂直 (ratio≈1.418 <= 1.80) */
    iccoa_crop_compute(&cfg, 1920, 720, 1920, 639, ICCOA_BRAND_XIAOMI, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_xiaomi_1920x720", &r, 1920, 639);
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "xiaomi stretch_fill dst=(%.1f,%.1f,%.1f,%.1f)", r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.v0) < 1e-5f && fabsf(r.dv - 1.0f) < 1e-5f,
           "xiaomi stretch_fill preserves 100%% vertical");
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.4178f) < 0.01f,
           "xiaomi stretch ratio=%.4f expected ~1.4178", r.scale_x / r.scale_y);

    /* 1e. OPPO 1280x720 & vivo 1920x1080（16:9 窄源）-> 全屏铺满 (0,84) 1920x555 且自动限幅 <= 1.80x、垂直居中裁边 */
    iccoa_crop_compute(&cfg, 1280, 720, 1920, 639, ICCOA_BRAND_OPPO, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_oppo_1280x720", &r, 1920, 639);
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "oppo stretch_fill full screen dst");
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.80f) < 1e-3f,
           "oppo stretch ratio clamped to 1.80 (got %.4f)", r.scale_x / r.scale_y);
    EXPECT(fabsf((r.v0 + r.dv * 0.5f) - 0.5f) < 1e-3f,
           "oppo single-app vertical trim must be centered (center=%.4f)", r.v0 + r.dv * 0.5f);

    iccoa_crop_compute(&cfg, 1920, 1080, 1920, 639, ICCOA_BRAND_VIVO, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_vivo_1920x1080", &r, 1920, 639);
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "vivo stretch_fill full screen dst");
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.80f) < 1e-3f,
           "vivo stretch ratio clamped to 1.80 (got %.4f)", r.scale_x / r.scale_y);

    /* 1f. stretch_max_ratio=0（纯全幅无裁切拉伸）：即使 1280x720 也 100% 保留 v0=0, dv=1 铺满全屏 */
    cfg.stretch_max_ratio = 0.0f;
    iccoa_crop_compute(&cfg, 1280, 720, 1920, 639, ICCOA_BRAND_OPPO, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_unbounded_oppo", &r, 1920, 639);
    EXPECT(fabsf(r.v0) < 1e-5f && fabsf(r.dv - 1.0f) < 1e-5f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "stretch_max_ratio=0 must preserve 100%% vertical and full screen");
    cfg.stretch_max_ratio = 1.80f;

    /* 1g. 全量多分辨率覆盖（含非标准、窄屏、超宽屏 3840x600）全部铺满 (0,84) 1920x555 且不越界 */
    const int res_list[][2] = {
        {1600, 720}, {1440, 640}, {2560, 1080}, {800, 480}, {1366, 768},
        {2400, 1080}, {1024, 600}, {2560, 600}, {3200, 720}, {3840, 600}
    };
    for (size_t i = 0; i < sizeof(res_list) / sizeof(res_list[0]); i++) {
        iccoa_crop_compute(&cfg, res_list[i][0], res_list[i][1], 1920, 639, ICCOA_BRAND_GENERIC, 0, &r);
        char tag[64];
        snprintf(tag, sizeof(tag), "stretch_fill_generic_%dx%d", res_list[i][0], res_list[i][1]);
        check_uv_and_dst_bounds(tag, &r, 1920, 639);
        EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
               fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
               "%s must fill (0,84,1920,555), got (%.1f,%.1f,%.1f,%.1f)",
               tag, r.dst_x, r.dst_y, r.dst_w, r.dst_h);
        float rr = r.scale_x / r.scale_y;
        float inv_rr = r.scale_y / r.scale_x;
        EXPECT(rr <= 1.805f && inv_rr <= 1.805f,
               "%s stretch ratio out of 1.80 bound: sx/sy=%.3f", tag, rr);
        EXPECT(r.feather[2] == 0.0f && r.radius_px == 0.0f, "%s zero feather/radius", tag);
    }

    /* 1h. 不同仪表屏幕尺寸自适应（例如 1280x480 或 1920x720） */
    iccoa_crop_compute(&cfg, 1664, 736, 1280, 480, ICCOA_BRAND_SAMSUNG, 0, &r);
    check_uv_and_dst_bounds("stretch_fill_1280x480_win", &r, 1280, 480);
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1280.0f) < 0.05f && fabsf(r.dst_h - 396.0f) < 0.05f,
           "1280x480 cluster adapts automatically to (0,84,1280,396)");

    /* 1i. 开启分屏检测 + 命中分屏卡片时，stretch_fill 同样全屏铺满且车标稳居 y=480 */
    cfg.layout = ICCOA_LAYOUT_AUTO;
    cfg.auto_split_detect = 1;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 1, &r);
    check_uv_and_dst_bounds("stretch_fill_samsung_split", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_STRETCH_FILL && r.eff_split == 1, "split under stretch_fill");
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "split card fills full screen (0,84,1920,555)");
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.80f) < 1e-3f, "split card stretch clamped to 1.80");
    EXPECT(fabsf(r.car_dst_y - 480.0f) < 1.5f, "split card car_dst_y=%.2f expected ~480", r.car_dst_y);
    cfg.layout = ICCOA_LAYOUT_FULLSCREEN;
    cfg.auto_split_detect = 0;

    /* 1j. keep_dock=1：保留左 Dock 同样铺满全屏 */
    cfg.keep_dock = 1;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    EXPECT(fabsf(r.u0) < 1e-5f && fabsf(r.du - 1.0f) < 1e-5f &&
           fabsf(r.dst_x) < 0.01f && fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 555.0f) < 0.05f,
           "keep_dock=1 full screen");
    cfg.keep_dock = 0;

    /* 1k. 经典 capture=h264 整数 Blit 矩形导出（stretch_fill 三星 1664x736 -> 偶数源 + (0,84,1920,555)） */
    iccoa_blit_rects_t br;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    iccoa_crop_to_blit_rects(&r, 1664, 736, 1920, 639, &br);
    EXPECT((br.sx & 1) == 0 && (br.sy & 1) == 0 && (br.sw & 1) == 0 && (br.sh & 1) == 0,
           "stretch_fill blit src must be YV12 even-aligned: (%d,%d,%d,%d)", br.sx, br.sy, br.sw, br.sh);
    EXPECT(br.sx == 140 && br.sy == 0 && br.sw == 1524 && br.sh == 736,
           "stretch_fill blit src expected (140,0,1524,736) got (%d,%d,%d,%d)", br.sx, br.sy, br.sw, br.sh);
    EXPECT(br.dx == 0 && br.dy == 84 && br.dw == 1920 && br.dh == 555 && br.need_clear_black == 1,
           "stretch_fill blit dst expected (0,84,1920,555) clear=1 got (%d,%d,%d,%d) clear=%d",
           br.dx, br.dy, br.dw, br.dh, br.need_clear_black);

    /* safe_top_px=0 -> 整窗 1920x639 铺满且 need_clear_black==0 */
    cfg.safe_top_px = 0;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    iccoa_crop_to_blit_rects(&r, 1664, 736, 1920, 639, &br);
    EXPECT(br.dx == 0 && br.dy == 0 && br.dw == 1920 && br.dh == 639 && br.need_clear_black == 0,
           "stretch_fill safe_top=0 expected (0,0,1920,639) clear=0");
}

/* ---- 测试 2：v1.8 safe_fit 向后兼容模式全分辨率与边界验证 ---- */
static void test_safe_fit_legacy_compat(void) {
    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);
    cfg.mode = ICCOA_MODE_SAFE_FIT;
    cfg.safe_top_px = 84;
    cfg.safe_bottom_px = 19;
    cfg.card_radius_px = 14.0f;
    cfg.fit_max_stretch = 1.00f;

    iccoa_crop_result_t r;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    check_zero_distortion_and_bounds("safe_fit_samsung_1664x736", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_SAFE_FIT, "safe_fit eff_mode");
    EXPECT(fabsf(r.dst_x - 405.04f) < 0.25f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1109.91f) < 0.25f && fabsf(r.dst_h - 536.0f) < 0.05f,
           "samsung safe_fit rect=(%.2f,%.2f,%.2f,%.2f)", r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.radius_px - 14.0f) < 1e-4f, "safe_fit radius_px==14");

    cfg.fit_max_stretch = 1.12f;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.12f) < 1e-4f, "fit_max_stretch=1.12");

    cfg.fit_max_stretch = 2.00f;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    EXPECT(fabsf(r.scale_x / r.scale_y - 1.25f) < 1e-4f, "fit_max_stretch clamped to 1.25");
}

/* ---- 测试 3：safe_fill / center_feather / auto 模式验证（auto 不再退回居中窄框） ---- */
static void test_safe_fill_and_auto_modes(void) {
    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);
    cfg.mode = ICCOA_MODE_AUTO;
    cfg.layout = ICCOA_LAYOUT_AUTO;
    cfg.auto_split_detect = 1;
    iccoa_crop_result_t r;

    /* 3a. 三星 S26U 1664x736 全屏 -> auto 命中 safe_fill，dst=(0,84) 1920x555，car_dst_y == 480 */
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    check_zero_distortion_and_bounds("safe_fill_samsung_full", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_ASPECT_FILL, "samsung full auto -> safe_fill");
    EXPECT(r.eff_split == 0, "samsung full eff_split==0");
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.1f && fabsf(r.dst_h - 555.0f) < 0.1f,
           "samsung safe_fill dst rect=(%.1f,%.1f,%.1f,%.1f)", r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.car_dst_y - 480.0f) < 0.5f, "samsung safe_fill car_dst_y=%.2f expected 480", r.car_dst_y);

    /* 3b. 三星 S26U 1664x736 分屏 -> auto 命中 stretch_fill 铺满全屏（不再退回居中窄框！） */
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 1, &r);
    check_uv_and_dst_bounds("auto_samsung_split_fullscreen", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_STRETCH_FILL && r.eff_split == 1,
           "samsung split under auto must use stretch_fill fullscreen");
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y - 84.0f) < 0.05f &&
           fabsf(r.dst_w - 1920.0f) < 0.1f && fabsf(r.dst_h - 555.0f) < 0.1f,
           "auto split must fill full screen (0,84,1920,555)");
    EXPECT(fabsf(r.car_dst_y - 480.0f) < 1.5f, "auto split car_dst_y=%.2f expected ~480", r.car_dst_y);

    /* 3c. OPPO 1280x720 单开（roi_ar=1.62 < 1.75）在 auto 下也铺满全屏 stretch_fill，不退居中窄框 */
    iccoa_crop_compute(&cfg, 1280, 720, 1920, 639, ICCOA_BRAND_OPPO, 0, &r);
    EXPECT(r.eff_mode == ICCOA_MODE_STRETCH_FILL && fabsf(r.dst_x) < 0.01f && fabsf(r.dst_w - 1920.0f) < 0.1f,
           "oppo 1280x720 under auto must fill full screen");

    /* 3d. 显式指定 center_feather 仍保持 0% 畸变 + 左右羽化向后兼容 */
    cfg.mode = ICCOA_MODE_CENTER_FEATHER;
    cfg.feather_px = 48.0f;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 1, &r);
    check_zero_distortion_and_bounds("center_feather_samsung_split", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_CENTER_FEATHER && r.eff_split == 1, "explicit center_feather");
    EXPECT(fabsf(r.feather[2] - (48.0f / r.dst_w)) < 1e-4f, "center_feather feather_uv");
    EXPECT(fabsf(r.car_dst_y - 480.0f) < 0.5f, "center_feather car_dst_y==480");
}

/* ---- 测试 4：9 品牌 Profile 映射与 INI 配置解析/覆盖/别名兼容（含 hicar_crop.conf 与旧配置缺省兼容） ---- */
static void test_profiles_and_ini(const char *conf_path, const char *hicar_conf_path) {
    const char *names[ICCOA_BRAND_COUNT] = {
        "generic", "samsung", "xiaomi", "oppo", "vivo", "honor", "meizu", "fullscreen", "huawei"
    };
    for (int i = 0; i < ICCOA_BRAND_COUNT; i++) {
        EXPECT(strcmp(iccoa_brand_name(i), names[i]) == 0, "brand %d name mismatch", i);
        EXPECT(iccoa_brand_from_name(names[i]) == i, "brand %s id mismatch", names[i]);
    }
    EXPECT(iccoa_brand_from_name("OnePlus") == ICCOA_BRAND_OPPO, "OnePlus alias -> oppo");
    EXPECT(iccoa_brand_from_name("Redmi") == ICCOA_BRAND_XIAOMI, "Redmi alias -> xiaomi");
    EXPECT(iccoa_brand_from_name("iQOO") == ICCOA_BRAND_VIVO, "iQOO alias -> vivo");
    EXPECT(iccoa_brand_from_name("HiCar") == ICCOA_BRAND_HUAWEI, "HiCar alias -> huawei");
    EXPECT(iccoa_brand_from_name("HarmonyOS") == ICCOA_BRAND_HUAWEI, "HarmonyOS alias -> huawei");

    /* 加载真实旧版默认配置文件 cluster_v17/iccoa_crop.conf：验证零破坏旧配置，缺省双态字段自动填默认值 */
    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);
    EXPECT(iccoa_crop_load_file(&cfg, conf_path) == 0, "failed to load default conf: %s", conf_path);
    EXPECT(cfg.mode == ICCOA_MODE_OEM_DIAL, "conf default mode=oem_dial");
    EXPECT(cfg.safe_left_px == 400 && cfg.safe_right_px == 400, "conf safe_left/right_px=400");
    EXPECT(fabsf(cfg.oem_max_stretch - 1.15f) < 1e-4f, "conf oem_max_stretch=1.15");
    EXPECT(cfg.layout == ICCOA_LAYOUT_FULLSCREEN, "conf layout=fullscreen");
    EXPECT(cfg.auto_split_detect == 0, "conf auto_split_detect=0");
    EXPECT(cfg.safe_top_px == 84, "conf safe_top_px=84");
    EXPECT(cfg.safe_bottom_px == 0, "conf safe_bottom_px=0");
    EXPECT(fabsf(cfg.stretch_max_ratio - 1.80f) < 1e-4f, "conf stretch_max_ratio=1.80");
    EXPECT(fabsf(cfg.fit_max_stretch - 1.00f) < 1e-4f, "conf fit_max_stretch=1.00");
    EXPECT(fabsf(cfg.card_radius_px) < 1e-4f, "conf card_radius_px=0");
    EXPECT(cfg.keep_dock == 0, "conf keep_dock=0");
    EXPECT(fabsf(cfg.feather_px) < 1e-4f, "conf feather_px=0");
    EXPECT(cfg.dual_state_mode == ICCOA_DUAL_AUTO, "legacy conf defaults dual_state_mode=auto");
    EXPECT(cfg.desktop_bg_style == ICCOA_BG_BLUR_FILL, "legacy conf defaults desktop_bg_style=blur_fill");
    EXPECT(fabsf(cfg.desktop_feather_px - 56.0f) < 1e-4f, "legacy conf defaults desktop_feather_px=56");
    EXPECT(cfg.transition_ms == 300, "legacy conf defaults transition_ms=300");
    EXPECT(cfg.desktop_detect_scope == ICCOA_SCOPE_ICON_ONLY, "legacy conf defaults scope=icon_only");
    EXPECT(fabsf(cfg.profiles[ICCOA_BRAND_SAMSUNG].full.left - 0.0841f) < 1e-4f, "samsung full left");
    EXPECT(fabsf(cfg.profiles[ICCOA_BRAND_SAMSUNG].split.right - 0.2668f) < 1e-4f, "samsung split right");
    EXPECT(fabsf(cfg.profiles[ICCOA_BRAND_SAMSUNG].split.src_ay - 0.689f) < 1e-4f, "samsung split src_ay");

    /* 加载华为 HiCar 配置文件 cluster_v17/hicar_crop.conf */
    if (hicar_conf_path && hicar_conf_path[0]) {
        iccoa_crop_config_t hcfg;
        iccoa_crop_config_init_for_source(&hcfg, CL_SRC_HICAR);
        EXPECT(iccoa_crop_load_file(&hcfg, hicar_conf_path) == 0, "failed to load hicar conf: %s", hicar_conf_path);
        EXPECT(hcfg.source_type == CL_SRC_HICAR, "hicar conf preserves CL_SRC_HICAR");
        EXPECT(hcfg.mode == ICCOA_MODE_OEM_DIAL, "hicar conf default mode=oem_dial");
        EXPECT(hcfg.safe_left_px == 400 && hcfg.safe_right_px == 400, "hicar safe_left/right_px=400");
        EXPECT(hcfg.profiles[ICCOA_BRAND_HUAWEI].full.crop_left_px == 136, "hicar [huawei] crop_left_px=136");
        EXPECT(hcfg.dual_state_mode == ICCOA_DUAL_AUTO, "hicar dual_state_mode=auto");
        EXPECT(hcfg.desktop_bg_style == ICCOA_BG_BLUR_FILL, "hicar desktop_bg_style=blur_fill");
        EXPECT(fabsf(hcfg.desktop_feather_px - 56.0f) < 1e-4f, "hicar desktop_feather_px=56");
        EXPECT(hcfg.transition_ms == 300, "hicar transition_ms=300");
        EXPECT(hcfg.desktop_detect_scope == ICCOA_SCOPE_ICON_ONLY, "hicar scope=icon_only");
    }

    /* 测试全部 mode 字符串向后兼容别名 */
    struct { const char *str; int exp; } mode_aliases[] = {
        { "stretch_fill",       ICCOA_MODE_STRETCH_FILL },
        { "fullscreen_stretch", ICCOA_MODE_STRETCH_FILL },
        { "smart_stretch",      ICCOA_MODE_STRETCH_FILL },
        { "fullscreen",         ICCOA_MODE_STRETCH_FILL },
        { "stretch",            ICCOA_MODE_STRETCH_FILL },
        { "safe_fit",           ICCOA_MODE_SAFE_FIT },
        { "fit",                ICCOA_MODE_SAFE_FIT },
        { "safe_fill",          ICCOA_MODE_ASPECT_FILL },
        { "aspect_fill",        ICCOA_MODE_ASPECT_FILL },
        { "fill",               ICCOA_MODE_ASPECT_FILL },
        { "center_feather",     ICCOA_MODE_CENTER_FEATHER },
        { "feather",            ICCOA_MODE_CENTER_FEATHER },
        { "oem_dial",           ICCOA_MODE_OEM_DIAL },
        { "oem_center",         ICCOA_MODE_OEM_DIAL },
        { "oem",                ICCOA_MODE_OEM_DIAL },
        { "dial",               ICCOA_MODE_OEM_DIAL },
        { "auto",               ICCOA_MODE_AUTO },
    };
    for (size_t i = 0; i < sizeof(mode_aliases) / sizeof(mode_aliases[0]); i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "[global]\nmode = %s\n", mode_aliases[i].str);
        EXPECT(iccoa_crop_parse_ini_text(&cfg, buf) == 0, "parse mode alias %s", mode_aliases[i].str);
        EXPECT(cfg.mode == mode_aliases[i].exp, "mode alias %s -> %d (got %d)",
               mode_aliases[i].str, mode_aliases[i].exp, cfg.mode);
    }

    /* 测试新增字段解析与边界钳位 */
    const char *custom_ini =
        "# override test\n"
        "[global]\n"
        "mode = stretch_fill\n"
        "safe_top_px = 999\n"
        "safe_bottom_px = 500\n"
        "stretch_max_ratio = 9.5\n"
        "fit_max_stretch = 1.99\n"
        "card_radius_px = 88.0\n"
        "keep_dock = true\n"
        "brand = oppo\n"
        "\n"
        "[oppo_split]\n"
        "roi_left = 0.10\n"
        "roi_right = 0.35\n"
        "zoom = 1.15\n"
        "\n"
        "[xiaomi]\n"
        "roi_left = 0.99 ; should clamp\n"
        "roi_right = 0.99\n";
    EXPECT(iccoa_crop_parse_ini_text(&cfg, custom_ini) == 0, "parse custom ini");
    EXPECT(cfg.mode == ICCOA_MODE_STRETCH_FILL, "override mode=stretch_fill");
    EXPECT(cfg.safe_top_px == 200, "safe_top_px clamped to 200 (got %d)", cfg.safe_top_px);
    EXPECT(cfg.safe_bottom_px == 120, "safe_bottom_px clamped to 120 (got %d)", cfg.safe_bottom_px);
    EXPECT(fabsf(cfg.stretch_max_ratio - 4.00f) < 1e-4f, "stretch_max_ratio clamped to 4.00");
    EXPECT(fabsf(cfg.fit_max_stretch - 1.25f) < 1e-4f, "fit_max_stretch clamped to 1.25");
    EXPECT(fabsf(cfg.card_radius_px - 32.0f) < 1e-4f, "card_radius_px clamped to 32");
    EXPECT(cfg.keep_dock == 1, "keep_dock=true -> 1");
    EXPECT(cfg.force_brand == ICCOA_BRAND_OPPO, "override force_brand=oppo");
    EXPECT(fabsf(cfg.profiles[ICCOA_BRAND_OPPO].split.right - 0.35f) < 1e-4f, "override oppo_split right");
    EXPECT(fabsf(cfg.profiles[ICCOA_BRAND_OPPO].split.zoom - 1.15f) < 1e-4f, "override oppo_split zoom");
    EXPECT(cfg.profiles[ICCOA_BRAND_XIAOMI].full.left + cfg.profiles[ICCOA_BRAND_XIAOMI].full.right <= 0.901f,
           "clamped roi sum <= 0.90");

    /* 测试 stretch_max_ratio=0 与低界钳位 */
    const char *low_ini =
        "[global]\n"
        "mode = stretch_fill\n"
        "layout = split\n"
        "safe_top_px = -20\n"
        "safe_bottom_px = -5\n"
        "stretch_max_ratio = 0\n"
        "fit_max_stretch = 0.2\n"
        "card_radius_px = -4\n"
        "keep_dock = 0\n";
    EXPECT(iccoa_crop_parse_ini_text(&cfg, low_ini) == 0, "parse low_ini");
    EXPECT(cfg.safe_top_px == 0 && cfg.safe_bottom_px == 0 &&
           fabsf(cfg.stretch_max_ratio) < 1e-4f &&
           fabsf(cfg.fit_max_stretch - 1.00f) < 1e-4f &&
           fabsf(cfg.card_radius_px) < 1e-4f && cfg.keep_dock == 0,
           "low bounds clamped cleanly");
    iccoa_crop_result_t r;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_GENERIC, 0, &r);
    check_uv_and_dst_bounds("custom_ini_override", &r, 1920, 639);
    EXPECT(r.eff_brand == ICCOA_BRAND_OPPO && r.eff_split == 1 && r.eff_mode == ICCOA_MODE_STRETCH_FILL,
           "custom_ini override applied");
    EXPECT(fabsf(r.dst_x) < 0.01f && fabsf(r.dst_y) < 0.01f &&
           fabsf(r.dst_w - 1920.0f) < 0.05f && fabsf(r.dst_h - 639.0f) < 0.05f,
           "safe_top=0 stretch_fill covers full 1920x639");
}

/* ---- 测试 5：SHM V2 防伪解析与 CarPlay 零污染兼容 ---- */
static uint32_t g_mock_alive_pid = 0;
static int mock_pid_alive(uint32_t pid) {
    return (pid > 1u && pid == g_mock_alive_pid) ? 1 : 0;
}

static void test_shm_v2_auth(void) {
    cluster_h264_shm_t *shm = (cluster_h264_shm_t *)calloc(1, sizeof(cluster_h264_shm_t));
    EXPECT(shm != NULL, "alloc V2 shm");
    EXPECT(sizeof(cluster_h264_shm_t) == 2097184u, "CLUSTER_SHM_V2_SIZE == 2097184");
    if (!shm) return;

    const cluster_h264_shm_base_t *base = (const cluster_h264_shm_base_t *)shm;
    const cluster_h264_shm_ext_t *ext = (const cluster_h264_shm_ext_t *)((const uint8_t *)shm + CLUSTER_SHM_BASE_SIZE);
    cluster_shm_meta_t meta;

    shm->magic = CLUSTER_SHM_MAGIC;
    shm->flags = (100u << 8) | CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->ext_magic = CLUSTER_SHM_EXT_MAGIC;
    shm->reserved[0] = 0u;
    shm->reserved[1] = 0u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.brand_id == 0 && meta.writer_pid == 0 && meta.iccoa_dead == 0,
           "cl_probe.so V2 must resolve as CL_SRC_CARPLAY");

    cluster_shm_parse_meta_ex(base, NULL, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.iccoa_dead == 0, "V1 shm must resolve as CL_SRC_CARPLAY");

    g_mock_alive_pid = 4242u;
    shm->flags = (101u << 8) | (CLUSTER_SHM_SRC_ICCOA << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[0] = CLUSTER_EXT_META_MAGIC | ((uint32_t)ICCOA_BRAND_SAMSUNG << 8) | CLUSTER_SHM_SRC_ICCOA;
    shm->reserved[1] = 4242u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_ICCOA, "valid ICCOA must resolve as CL_SRC_ICCOA");
    EXPECT(meta.brand_id == ICCOA_BRAND_SAMSUNG, "brand_id == 1 (samsung)");
    EXPECT(meta.writer_pid == 4242u && meta.iccoa_dead == 0, "writer_pid == 4242, alive");

    g_mock_alive_pid = 9999u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY, "dead ICCOA writer must NOT be treated as active ICCOA");
    EXPECT(meta.iccoa_dead == 1 && meta.writer_dead == 1 && meta.dead_source == CL_SRC_ICCOA && meta.writer_pid == 4242u,
           "dead ICCOA must report iccoa_dead=1, writer_dead=1, dead_source=ICCOA and dead pid");

    /* HiCar 三源协议验证 (src_bits=3, "HC"=0x48430000, brand_id=1 -> huawei) */
    g_mock_alive_pid = 7788u;
    shm->flags = (102u << 8) | (CLUSTER_SHM_SRC_HICAR << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[0] = CLUSTER_EXT_META_MAGIC_HICAR | (1u << 8) | CLUSTER_SHM_SRC_HICAR;
    shm->reserved[1] = 7788u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_HICAR && CL_SRC_IS_MIRROR(meta.source), "valid HiCar must resolve as CL_SRC_HICAR");
    EXPECT(meta.brand_id == 1u && iccoa_map_source_brand(CL_SRC_HICAR, meta.brand_id) == ICCOA_BRAND_HUAWEI,
           "HiCar brand_id=1 must map to ICCOA_BRAND_HUAWEI");
    EXPECT(iccoa_map_source_brand(CL_SRC_HICAR, 2) == ICCOA_BRAND_HONOR, "HiCar brand_id=2 -> HONOR");
    EXPECT(iccoa_map_source_brand(CL_SRC_HICAR, 7) == ICCOA_BRAND_FULLSCREEN, "HiCar brand_id=7 -> FULLSCREEN");
    EXPECT(meta.writer_pid == 7788u && meta.writer_dead == 0 && meta.iccoa_dead == 0, "HiCar alive pid");

    /* HiCar 写端死亡：writer_dead=1, dead_source=CL_SRC_HICAR, 不误设 iccoa_dead */
    g_mock_alive_pid = 9999u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && !CL_SRC_IS_MIRROR(meta.source), "dead HiCar must not resolve active");
    EXPECT(meta.writer_dead == 1 && meta.iccoa_dead == 0 && meta.dead_source == CL_SRC_HICAR && meta.writer_pid == 7788u,
           "dead HiCar must report writer_dead=1, dead_source=HICAR");

    /* 交叉伪造拒收：src=3 配 "IC" 或 src=2 配 "HC" 或低字节源不匹配均必须退回 CARPLAY */
    g_mock_alive_pid = 7788u;
    shm->flags = (103u << 8) | (CLUSTER_SHM_SRC_HICAR << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[0] = CLUSTER_EXT_META_MAGIC_ICCOA | (1u << 8) | CLUSTER_SHM_SRC_HICAR;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.writer_dead == 0, "src=HICAR with IC magic must fail");

    shm->flags = (104u << 8) | (CLUSTER_SHM_SRC_ICCOA << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[0] = CLUSTER_EXT_META_MAGIC_HICAR | (1u << 8) | CLUSTER_SHM_SRC_ICCOA;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.writer_dead == 0, "src=ICCOA with HC magic must fail");

    shm->flags = (105u << 8) | (CLUSTER_SHM_SRC_HICAR << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[0] = CLUSTER_EXT_META_MAGIC_HICAR | (1u << 8) | CLUSTER_SHM_SRC_ICCOA;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.writer_dead == 0, "src=HICAR with low_src=ICCOA must fail");

    g_mock_alive_pid = 4242u;
    shm->flags = (101u << 8) | (CLUSTER_SHM_SRC_ICCOA << CLUSTER_SHM_SRC_SHIFT) |
                 CLUSTER_SHM_FLAG_EXT_V2 | CLUSTER_SHM_FLAG_ACTIVE;
    shm->reserved[1] = 4242u;
    shm->reserved[0] = 0x12340000u | ((uint32_t)ICCOA_BRAND_XIAOMI << 8) | CLUSTER_SHM_SRC_ICCOA;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.iccoa_dead == 0 && meta.writer_dead == 0, "spoofed magic must fail auth");

    shm->reserved[0] = CLUSTER_EXT_META_MAGIC | ((uint32_t)ICCOA_BRAND_OPPO << 8) | CLUSTER_SHM_SRC_ICCOA;
    shm->ext_magic = 0xDEADBEEFu;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.iccoa_dead == 0, "invalid ext_magic must fail auth");

    shm->ext_magic = CLUSTER_SHM_EXT_MAGIC;
    shm->reserved[1] = 1u;
    cluster_shm_parse_meta_ex(base, ext, mock_pid_alive, &meta);
    EXPECT(meta.source == CL_SRC_CARPLAY && meta.iccoa_dead == 0, "pid<=1 must fail auth");

    shm->total_bytes = 100000u;
    shm->write_begin = 100000u + 4096u;
    EXPECT(cluster_shm_check_mid_overrun(base, ext, 90000u) == 0, "normal write_begin no overrun");
    shm->write_begin = 90000u + CLUSTER_RING_SIZE - 1024u;
    EXPECT(cluster_shm_check_mid_overrun(base, ext, 90000u) == 1, "wrapping write_begin must detect overrun");

    free(shm);
}

/* ---- 测试 6：6 套 160x64 样本自动分屏探测（含桌面应用列表 / 汽水音乐单开零误报）+ 20 帧滞回回归 ---- */
static uint16_t *load_rgb565_fixture(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t sz = 160u * 64u * 2u;
    uint16_t *buf = (uint16_t *)malloc(sz);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, sz, f);
    fclose(f);
    if (n != sz) { free(buf); return NULL; }
    return buf;
}

static uint8_t *rgb565_to_bgrx8888(const uint16_t *src, int w, int h) {
    uint8_t *dst = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!dst) return NULL;
    for (int i = 0; i < w * h; i++) {
        uint16_t p = src[i];
        int r5 = (p >> 11) & 31, g6 = (p >> 5) & 63, b5 = p & 31;
        dst[i * 4 + 0] = (uint8_t)((b5 << 3) | (b5 >> 2));
        dst[i * 4 + 1] = (uint8_t)((g6 << 2) | (g6 >> 4));
        dst[i * 4 + 2] = (uint8_t)((r5 << 3) | (r5 >> 2));
        dst[i * 4 + 3] = 255u;
    }
    return dst;
}

static void test_real_photo_split_detector(const char *fixture_dir) {
    char p_split[512], p_full[512], p_nsplit[512], p_nfull[512], p_launch[512], p_music[512];
    snprintf(p_split,  sizeof(p_split),  "%s/real_s26u_split_160x64.rgb565", fixture_dir);
    snprintf(p_full,   sizeof(p_full),   "%s/sim_amap_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_nsplit, sizeof(p_nsplit), "%s/night_s26u_split_160x64.rgb565", fixture_dir);
    snprintf(p_nfull,  sizeof(p_nfull),  "%s/night_amap_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_launch, sizeof(p_launch), "%s/sim_launcher_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_music,  sizeof(p_music),  "%s/sim_music_fullscreen_160x64.rgb565", fixture_dir);

    uint16_t *f_split  = load_rgb565_fixture(p_split);
    uint16_t *f_full   = load_rgb565_fixture(p_full);
    uint16_t *f_nsplit = load_rgb565_fixture(p_nsplit);
    uint16_t *f_nfull  = load_rgb565_fixture(p_nfull);
    uint16_t *f_launch = load_rgb565_fixture(p_launch);
    uint16_t *f_music  = load_rgb565_fixture(p_music);
    EXPECT(f_split && f_full && f_nsplit && f_nfull && f_launch && f_music,
           "load all 6 160x64 RGB565 fixtures from %s", fixture_dir);
    if (!f_split || !f_full || !f_nsplit || !f_nfull || !f_launch || !f_music) return;

    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);
    iccoa_split_detector_t det;
    iccoa_split_detector_init(&det);

    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES - 1; i++) {
        int st = iccoa_split_detect_rgb565(&det, &cfg, f_split, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
        EXPECT(det.last_vote == 1, "real photo split frame %d raw vote must be 1 (vgrad=%.2f bg=%.2f lr=%.2f)",
               i, det.last_vgrad, det.last_bg_dist, det.last_lr_min);
        EXPECT(st == 0, "hysteresis must hold 0 on frame %d (<20)", i + 1);
    }
    int st20 = iccoa_split_detect_rgb565(&det, &cfg, f_split, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
    EXPECT(st20 == 1, "frame 20 of real S26U split photo must flip to split=1!");
    printf("[INFO] Real S26U split photo detected: seam_x=%d vgrad=%.2f bg_dist=%.2f lr_min=%.2f\n",
           det.last_seam_x, det.last_vgrad, det.last_bg_dist, det.last_lr_min);

    for (int i = 0; i < 8; i++) {
        int st = iccoa_split_detect_rgb565(&det, &cfg, f_full, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
        EXPECT(det.last_vote == 0, "fullscreen frame raw vote must be 0");
        EXPECT(st == 1, "8-frame burst noise must NOT flip split state");
    }
    EXPECT(iccoa_split_detect_rgb565(&det, &cfg, f_split, 160, 64, 160, ICCOA_BRAND_SAMSUNG) == 1 && det.streak == 0,
           "return to split resets hysteresis streak");

    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES - 1; i++) {
        int st = iccoa_split_detect_rgb565(&det, &cfg, f_full, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
        EXPECT(det.last_vote == 0, "sim fullscreen frame %d raw vote must be 0", i);
        EXPECT(st == 1, "hysteresis must hold split=1 before 20 fullscreen frames");
    }
    int st_full = iccoa_split_detect_rgb565(&det, &cfg, f_full, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
    EXPECT(st_full == 0, "frame 20 of simulated fullscreen AMap must flip to fullscreen=0!");
    printf("[INFO] Simulated fullscreen AMap detected: seam_x=%d vgrad=%.2f bg_dist=%.2f lr_min=%.2f\n",
           det.last_seam_x, det.last_vgrad, det.last_bg_dist, det.last_lr_min);

    /* 单开非地图 App（桌面应用列表 & 汽水音乐）必须稳定为 fullscreen (0)，零误判为分屏！ */
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_rgb565(&det, &cfg, f_launch, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
        EXPECT(det.last_vote == 0, "launcher app grid must vote fullscreen=0");
    }
    EXPECT(det.is_split == 0, "launcher app grid must stay fullscreen=0");

    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_rgb565(&det, &cfg, f_music, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
        EXPECT(det.last_vote == 0, "music single-app must vote fullscreen=0");
    }
    EXPECT(det.is_split == 0, "music single-app must stay fullscreen=0");

    /* 从分屏切回单开桌面/汽水音乐：20 帧内可靠自动切回全屏 (0)！ */
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_rgb565(&det, &cfg, f_nsplit, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 1, "night split must detect split=1 (vgrad=%.2f bg=%.2f lr=%.2f)",
           det.last_vgrad, det.last_bg_dist, det.last_lr_min);
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_rgb565(&det, &cfg, f_nfull, 160, 64, 160, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 0, "night fullscreen must detect fullscreen=0");

    uint8_t *b_split  = rgb565_to_bgrx8888(f_split, 160, 64);
    uint8_t *b_full   = rgb565_to_bgrx8888(f_full, 160, 64);
    uint8_t *b_launch = rgb565_to_bgrx8888(f_launch, 160, 64);
    uint8_t *b_music  = rgb565_to_bgrx8888(f_music, 160, 64);
    iccoa_split_detector_init(&det);
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_bgrx8888(&det, &cfg, b_split, 160, 64, 160 * 4, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 1, "BGRX8888 probe must detect real S26U split=1");
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_bgrx8888(&det, &cfg, b_launch, 160, 64, 160 * 4, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 0, "BGRX8888 probe must flip split->fullscreen on launcher app grid");
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_bgrx8888(&det, &cfg, b_music, 160, 64, 160 * 4, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 0, "BGRX8888 probe must stay fullscreen on single-app music");
    for (int i = 0; i < ICCOA_SPLIT_HYST_FRAMES; i++) {
        iccoa_split_detect_bgrx8888(&det, &cfg, b_full, 160, 64, 160 * 4, ICCOA_BRAND_SAMSUNG);
    }
    EXPECT(det.is_split == 0, "BGRX8888 probe must stay fullscreen on AMap fullscreen");

    free(b_split);
    free(b_full);
    free(b_launch);
    free(b_music);
    free(f_split);
    free(f_full);
    free(f_nsplit);
    free(f_nfull);
    free(f_launch);
    free(f_music);
}

/* ---- 测试 7：crop_left_px 精准去 Dock 与双态 1:1 居中毛玻璃几何数学校验 ---- */
static void test_crop_left_px_and_dual_geometry(void) {
    iccoa_crop_config_t hcfg;
    iccoa_crop_config_init_for_source(&hcfg, CL_SRC_HICAR);
    iccoa_dual_state_result_t dres;

    /* 7a. HiCar [huawei] 默认 crop_left_px=136 (1664x736 -> 有效内容 1528x736) */
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1 /* HiCar Huawei brand_id=1 */, 0, 0.0f, &dres);
    EXPECT(dres.fg.eff_brand == ICCOA_BRAND_HUAWEI, "HiCar raw brand_id=1 -> HUAWEI");
    EXPECT(fabsf(dres.dock_crop_ratio - (136.0f / 1664.0f)) < 1e-4f,
           "HiCar default crop_left_px=136 -> u0=%.5f", dres.dock_crop_ratio);
    EXPECT(fabsf(dres.fg.dst_x) < 0.01f && fabsf(dres.fg.dst_y - 84.0f) < 0.05f &&
           fabsf(dres.fg.dst_w - 1920.0f) < 0.05f && fabsf(dres.fg.dst_h - 555.0f) < 0.05f,
           "HiCar App(t=0) full-width (0,84,1920,555)");
    EXPECT(dres.draw_bg == 0 && dres.use_alpha_feather == 0 && dres.ease < 0.001f,
           "HiCar App(t=0) skips blur pass (0 overhead)");

    /* 7b. e < 0.005 稳态快路径跳过模糊 */
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 0.02f, &dres);
    EXPECT(dres.ease < 0.005f && dres.draw_bg == 0 && dres.use_alpha_feather == 0,
           "e < 0.005 fast path must skip blur pass");

    /* 7c. HiCar 桌面态 (t=1.0)：1:1 严格等比居中 (~1152.2x555, dst_x≈383.9, 0.00% 畸变) + 56px Alpha 羽化 + 毛玻璃铺底 */
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 1.0f, &dres);
    check_zero_distortion_and_bounds("hicar_desktop_1to1_centered", &dres.fg, 1920, 639);
    float exp_w = (1664.0f - 136.0f) * (555.0f / 736.0f); /* 1152.228px */
    float exp_x = (1920.0f - exp_w) * 0.5f;              /* 383.886px */
    EXPECT(fabsf(dres.fg.dst_w - exp_w) < 0.25f && fabsf(dres.fg.dst_x - exp_x) < 0.25f &&
           fabsf(dres.fg.dst_y - 84.0f) < 0.05f && fabsf(dres.fg.dst_h - 555.0f) < 0.05f,
           "HiCar desktop rect=(%.2f,%.2f,%.2f,%.2f) expected (%.2f,84,%.2f,555)",
           dres.fg.dst_x, dres.fg.dst_y, dres.fg.dst_w, dres.fg.dst_h, exp_x, exp_w);
    EXPECT(dres.draw_bg == 1 && dres.use_alpha_feather == 1, "desktop enables blur bg + alpha feather");
    EXPECT(fabsf(dres.fg.feather[0] - 1.0f) < 1e-4f, "desktop feather[0]==1.0 (Alpha mode, no dark halo)");
    EXPECT(fabsf(dres.fg.feather[2] - (56.0f / exp_w)) < 1e-3f,
           "desktop feather_uv=%.5f expected %.5f", dres.fg.feather[2], 56.0f / exp_w);
    EXPECT(fabsf(dres.bg_x) < 0.01f && fabsf(dres.bg_y - 84.0f) < 0.05f &&
           fabsf(dres.bg_w - 1920.0f) < 0.05f && fabsf(dres.bg_h - 555.0f) < 0.05f,
           "frosted bg covers full safe area (0,84,1920,555)");
    EXPECT(fabsf(dres.bg_alpha - 1.0f) < 1e-4f && fabsf(dres.bg_darken - 0.22f) < 1e-4f,
           "bg_alpha=1.0, bg_darken=0.22");
    EXPECT(fabsf(dres.bg_du - (1.0f / 1.08f)) < 1e-4f && fabsf(dres.bg_u0 - (1.0f - dres.bg_du) * 0.5f) < 1e-4f,
           "bg 1.08x micro-zoom UV centered");

    /* 7d. 300ms 过渡中点 (t=0.5 -> ease=0.5) 插值单调对称校验 */
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 0.5f, &dres);
    float mid_w = 0.5f * (1920.0f + exp_w);
    EXPECT(fabsf(dres.ease - 0.5f) < 1e-4f && fabsf(dres.fg.dst_w - mid_w) < 0.3f &&
           fabsf(dres.fg.dst_x - (1920.0f - mid_w) * 0.5f) < 0.3f &&
           fabsf(dres.bg_alpha - 0.5f) < 1e-4f && dres.draw_bg == 1,
           "mid-transition t=0.5 smoothly interpolates width, centering and bg_alpha");

    /* 7e. desktop_bg_style=black：跳过模糊 Pass1 但前景仍 1:1 严格等比居中 */
    hcfg.desktop_bg_style = ICCOA_BG_BLACK;
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 1.0f, &dres);
    EXPECT(dres.draw_bg == 0 && fabsf(dres.fg.dst_w - exp_w) < 0.25f, "black bg skips Pass1, keeps 1:1 center");
    hcfg.desktop_bg_style = ICCOA_BG_BLUR_FILL;

    /* 7f. ICCOA 默认 [generic] crop_left_px=138 及配置文件全局覆写 */
    iccoa_crop_config_t icfg;
    iccoa_crop_config_init(&icfg);
    iccoa_dual_state_compute(&icfg, 1664, 736, 1920, 639, ICCOA_BRAND_GENERIC, 0, 1.0f, &dres);
    EXPECT(fabsf(dres.dock_crop_ratio - (138.0f / 1664.0f)) < 1e-4f,
           "ICCOA generic default crop_left_px=138 (got %.5f)", dres.dock_crop_ratio);
    check_zero_distortion_and_bounds("iccoa_generic_desktop_1to1", &dres.fg, 1920, 639);

    const char *override_ini =
        "[global]\n"
        "crop_left_px = 148\n"
        "dual_state_mode = always_desktop\n"
        "desktop_bg_style = black\n"
        "desktop_feather_px = 42\n"
        "transition_ms = 250\n"
        "desktop_detect_scope = icon_and_cards\n";
    EXPECT(iccoa_crop_parse_ini_text(&hcfg, override_ini) == 0, "parse dual-state INI overrides");
    EXPECT(hcfg.crop_left_px == 148 && hcfg.dual_state_mode == ICCOA_DUAL_ALWAYS_DESKTOP &&
           hcfg.desktop_bg_style == ICCOA_BG_BLACK && fabsf(hcfg.desktop_feather_px - 42.0f) < 1e-4f &&
           hcfg.transition_ms == 250 && hcfg.desktop_detect_scope == ICCOA_SCOPE_ICON_AND_CARDS,
           "all dual-state INI options parsed accurately");
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 1.0f, &dres);
    EXPECT(fabsf(dres.dock_crop_ratio - (148.0f / 1664.0f)) < 1e-4f, "global crop_left_px=148 overrides [huawei]");
    hcfg.keep_dock = 1;
    iccoa_dual_state_compute(&hcfg, 1664, 736, 1920, 639, 1, 0, 1.0f, &dres);
    EXPECT(fabsf(dres.dock_crop_ratio) < 1e-5f, "keep_dock=1 disables crop_left_px");
}

/* ---- 测试 8：desktop_detector 对图标桌面 vs 动态地图 vs 卡片首页判定 + 运动抑制 + 非对称滞回防抖 ---- */
static void fill_bgrx_hicar_desktop(uint8_t *buf, int dark_theme, int cols, int rows, int luma_shift) {
    const int W = 160, H = 64;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int r, g, b;
            if (x < 13) {
                /* 左侧 Huawei HiCar Dock (~136/1664 = 13px) */
                r = dark_theme ? 24 : 228;
                g = dark_theme ? 28 : 232;
                b = dark_theme ? 36 : 240;
            } else {
                /* 渐变壁纸（同时含水平与垂直渐变，模拟真实车机壁纸） */
                if (dark_theme) {
                    r = 16 + (y * 18) / H + (x * 12) / W + luma_shift;
                    g = 22 + (y * 22) / H + (x * 10) / W + luma_shift;
                    b = 40 + (y * 30) / H + (x * 14) / W + luma_shift;
                } else {
                    r = 185 - (y * 32) / H + (x * 14) / W + luma_shift;
                    g = 208 - (y * 22) / H - (x * 10) / W + luma_shift;
                    b = 232 - (y * 12) / H - (x * 16) / W + luma_shift;
                }
            }
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            size_t o = ((size_t)y * W + (size_t)x) * 4u;
            buf[o + 0] = (uint8_t)b;
            buf[o + 1] = (uint8_t)g;
            buf[o + 2] = (uint8_t)r;
            buf[o + 3] = 255u;
        }
    }
    /* 绘制 rows x cols 彩色应用图标网格（去 Dock 后 x=14..159） */
    static const uint8_t icon_pal[10][3] = {
        { 46, 204, 113 }, { 52, 152, 219 }, { 231, 76, 60 }, { 241, 196, 15 }, { 155, 89, 182 },
        { 26, 188, 156 }, { 230, 126, 34 }, { 236, 240, 241 }, { 59, 130, 246 }, { 244, 63, 94 }
    };
    int aw = W - 18;
    for (int ri = 0; ri < rows; ri++) {
        int cy = (rows == 1) ? 32 : (18 + ri * 26);
        for (int ci = 0; ci < cols; ci++) {
            int cx = 16 + ((ci * 2 + 1) * aw) / (cols * 2);
            const uint8_t *col = icon_pal[(ri * cols + ci) % 10];
            for (int dy = -5; dy <= 5; dy++) {
                for (int dx = -6; dx <= 6; dx++) {
                    int px = cx + dx, py = cy + dy;
                    if (px >= 14 && px < W - 2 && py >= 4 && py < H - 4) {
                        size_t o = ((size_t)py * W + (size_t)px) * 4u;
                        buf[o + 0] = col[2];
                        buf[o + 1] = col[1];
                        buf[o + 2] = col[0];
                    }
                }
            }
        }
    }
    /* 底部居中翻页小圆点（测试不破坏底部壁纸走廊） */
    for (int dx = -2; dx <= 2; dx++) {
        size_t o = ((size_t)58 * W + (size_t)(86 + dx)) * 4u;
        buf[o + 0] = 240; buf[o + 1] = 240; buf[o + 2] = 240;
    }
}

static void test_desktop_detector(const char *fixture_dir) {
    char p_split[512], p_full[512], p_nfull[512], p_launch[512], p_music[512];
    snprintf(p_split,  sizeof(p_split),  "%s/real_s26u_split_160x64.rgb565", fixture_dir);
    snprintf(p_full,   sizeof(p_full),   "%s/sim_amap_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_nfull,  sizeof(p_nfull),  "%s/night_amap_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_launch, sizeof(p_launch), "%s/sim_launcher_fullscreen_160x64.rgb565", fixture_dir);
    snprintf(p_music,  sizeof(p_music),  "%s/sim_music_fullscreen_160x64.rgb565", fixture_dir);

    uint16_t *f_split  = load_rgb565_fixture(p_split);
    uint16_t *f_full   = load_rgb565_fixture(p_full);
    uint16_t *f_nfull  = load_rgb565_fixture(p_nfull);
    uint16_t *f_launch = load_rgb565_fixture(p_launch);
    uint16_t *f_music  = load_rgb565_fixture(p_music);
    EXPECT(f_split && f_full && f_nfull && f_launch && f_music, "load fixtures for desktop_detector");
    if (!f_split || !f_full || !f_nfull || !f_launch || !f_music) return;

    uint8_t *b_split  = rgb565_to_bgrx8888(f_split,  160, 64);
    uint8_t *b_full   = rgb565_to_bgrx8888(f_full,   160, 64);
    uint8_t *b_nfull  = rgb565_to_bgrx8888(f_nfull,  160, 64);
    uint8_t *b_launch = rgb565_to_bgrx8888(f_launch, 160, 64);
    uint8_t *b_music  = rgb565_to_bgrx8888(f_music,  160, 64);
    uint8_t *b_hc_dark  = (uint8_t *)malloc(160u * 64u * 4u);
    uint8_t *b_hc_light = (uint8_t *)malloc(160u * 64u * 4u);
    uint8_t *b_hc_shift = (uint8_t *)malloc(160u * 64u * 4u);
    fill_bgrx_hicar_desktop(b_hc_dark,  1, 4, 2, 0);
    fill_bgrx_hicar_desktop(b_hc_light, 0, 5, 2, 0);
    fill_bgrx_hicar_desktop(b_hc_shift, 1, 4, 2, 22);

    iccoa_crop_config_t cfg;
    iccoa_crop_config_init_for_source(&cfg, CL_SRC_HICAR);
    iccoa_desktop_detector_t det;
    iccoa_desktop_detector_init(&det);

    uint64_t t_ms = 1000ULL;

    /* 8a. 10Hz 抽样节流验证：30fps 间隔 (33ms) 仅按 ~100ms 计数 */
    iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_dark, 160, 64, 640, 1664, 1, t_ms, 0);
    EXPECT(det.samples == 1u, "first sample runs immediately");
    iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_dark, 160, 64, 640, 1664, 1, t_ms + 33ULL, 0);
    iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_dark, 160, 64, 640, 1664, 1, t_ms + 66ULL, 0);
    EXPECT(det.samples == 1u, "33ms/66ms sub-100ms frames must be throttled at 10Hz");
    iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_dark, 160, 64, 640, 1664, 1, t_ms + 100ULL, 0);
    EXPECT(det.samples == 2u, "100ms frame triggers 2nd 10Hz sample");

    /* 8b. 华为深色 2x4 桌面：第 7 次仍保持 APP(0)，第 8 次 (~0.8s) 收回至 DESKTOP(1) */
    for (int i = 2; i < ICCOA_DESKTOP_SHRINK_HITS; i++) {
        t_ms = 1000ULL + (uint64_t)i * 100ULL;
        int st = iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_dark, 160, 64, 640, 1664, 1, t_ms, 0);
        EXPECT(det.last_raw_vote == 1, "HiCar dark 2x4 desktop sample %d raw_vote==1 (blobs=%d corr=%d bg=%.2f perim=%.2f)",
               i, det.last_blobs, det.last_corridors, det.last_bg_ratio, det.last_perim_smooth);
        if (i < ICCOA_DESKTOP_SHRINK_HITS - 1) {
            EXPECT(st == 0, "0.8s shrink debounce holds APP before sample 8 (at %d)", i + 1);
        } else {
            EXPECT(st == 1, "sample 8 (0.8s) flips APP -> DESKTOP!");
        }
    }
    printf("[INFO] HiCar dark desktop: blobs=%d corr=%d bg=%.2f perim=%.2f\n",
           det.last_blobs, det.last_corridors, det.last_bg_ratio, det.last_perim_smooth);

    /* 8c. 切入高德全屏地图：仅需 4 次 (~0.4s) 干脆展开为 APP(0)！ */
    for (int i = 0; i < ICCOA_DESKTOP_EXPAND_HITS; i++) {
        t_ms += 100ULL;
        int st = iccoa_desktop_detect_bgrx8888(&det, &cfg, b_full, 160, 64, 640, 1664, 1, t_ms, 0);
        EXPECT(det.last_raw_vote == 0, "AMap fullscreen raw_vote==0 (blobs=%d corr=%d)", det.last_blobs, det.last_corridors);
        if (i < ICCOA_DESKTOP_EXPAND_HITS - 1) {
            EXPECT(st == 1, "0.4s expand debounce holds DESKTOP before sample 4");
        } else {
            EXPECT(st == 0, "sample 4 (0.4s) flips DESKTOP -> APP!");
        }
    }

    /* 8d. 夜间高德全屏 & 汽水音乐全屏：持续 10 次稳态为 APP(0)，零误缩 */
    for (int i = 0; i < 10; i++) {
        t_ms += 100ULL;
        int st = iccoa_desktop_detect_bgrx8888(&det, &cfg, b_nfull, 160, 64, 640, 1664, 1, t_ms, 0);
        EXPECT(st == 0 && det.last_raw_vote == 0,
               "night AMap must stay APP(0) (i=%d st=%d raw=%d blobs=%d corr=%d bg=%.2f perim=%.2f mad=%.2f)",
               i, st, det.last_raw_vote, det.last_blobs, det.last_corridors,
               det.last_bg_ratio, det.last_perim_smooth, det.last_motion_mad);
    }
    for (int i = 0; i < 10; i++) {
        t_ms += 100ULL;
        int st = iccoa_desktop_detect_bgrx8888(&det, &cfg, b_music, 160, 64, 640, 1664, 1, t_ms, 0);
        EXPECT(st == 0 && det.last_raw_vote == 0, "fullscreen music must stay APP(0) (blobs=%d corr=%d)",
               det.last_blobs, det.last_corridors);
    }

    /* 8e. 实拍三星/ICCOA 图标桌面 (sim_launcher_fullscreen) & 华为浅色渐变 2x5 桌面均正确识别为 DESKTOP(1) */
    iccoa_crop_config_t icfg;
    iccoa_crop_config_init(&icfg);
    iccoa_desktop_detector_init(&det);
    t_ms = 5000ULL;
    for (int i = 0; i < ICCOA_DESKTOP_SHRINK_HITS; i++) {
        t_ms += 100ULL;
        iccoa_desktop_detect_bgrx8888(&det, &icfg, b_launch, 160, 64, 640, 1664, ICCOA_BRAND_SAMSUNG, t_ms, 0);
        EXPECT(det.last_raw_vote == 1, "sim_launcher_fullscreen raw_vote==1 (blobs=%d corr=%d bg=%.2f perim=%.2f)",
               det.last_blobs, det.last_corridors, det.last_bg_ratio, det.last_perim_smooth);
    }
    EXPECT(det.is_desktop == 1, "sim_launcher_fullscreen stabilizes to DESKTOP(1)");

    iccoa_desktop_detector_init(&det);
    t_ms = 8000ULL;
    for (int i = 0; i < ICCOA_DESKTOP_SHRINK_HITS; i++) {
        t_ms += 100ULL;
        iccoa_desktop_detect_bgrx8888(&det, &cfg, b_hc_light, 160, 64, 640, 1664, 1, t_ms, 0);
        EXPECT(det.last_raw_vote == 1, "HiCar light 2x5 desktop raw_vote==1 (blobs=%d corr=%d)",
               det.last_blobs, det.last_corridors);
    }
    EXPECT(det.is_desktop == 1, "HiCar light 2x5 desktop stabilizes to DESKTOP(1)");

    /* 8f. 0.5s 帧间运动抑制 (MAD > 5.0)：动态画面严禁误入桌面态 */
    iccoa_desktop_detector_init(&det);
    t_ms = 12000ULL;
    int saw_motion_sup = 0;
    for (int i = 0; i < 14; i++) {
        t_ms += 100ULL;
        const uint8_t *frm = (i & 1) ? b_hc_shift : b_hc_dark;
        int st = iccoa_desktop_detect_bgrx8888(&det, &cfg, frm, 160, 64, 640, 1664, 1, t_ms, 0);
        if (det.last_motion_sup) saw_motion_sup = 1;
        EXPECT(st == 0, "moving frames (MAD>5) must NEVER enter DESKTOP (sample %d mad=%.2f)", i, det.last_motion_mad);
    }
    EXPECT(saw_motion_sup == 1, "motion suppression flag triggered on MAD > 5.0");

    /* 8g. 卡片式分屏首页：默认 icon_only 下全宽铺满 APP(0)；切 icon_and_cards 后识别为 DESKTOP(1) */
    iccoa_desktop_detector_init(&det);
    icfg.desktop_detect_scope = ICCOA_SCOPE_ICON_ONLY;
    t_ms = 20000ULL;
    for (int i = 0; i < 10; i++) {
        t_ms += 100ULL;
        int st = iccoa_desktop_detect_bgrx8888(&det, &icfg, b_split, 160, 64, 640, 1664, ICCOA_BRAND_SAMSUNG, t_ms, 0);
        EXPECT(st == 0 && det.last_raw_vote == 0, "split cards under icon_only must stay APP(0)");
    }
    icfg.desktop_detect_scope = ICCOA_SCOPE_ICON_AND_CARDS;
    for (int i = 0; i < ICCOA_DESKTOP_SHRINK_HITS; i++) {
        t_ms += 100ULL;
        iccoa_desktop_detect_bgrx8888(&det, &icfg, b_split, 160, 64, 640, 1664, ICCOA_BRAND_SAMSUNG, t_ms, 0);
        EXPECT(det.last_card_vote == 1 && det.last_raw_vote == 1, "split cards under icon_and_cards votes DESKTOP");
    }
    EXPECT(det.is_desktop == 1, "split cards under icon_and_cards stabilizes to DESKTOP(1)");

    free(b_split); free(b_full); free(b_nfull); free(b_launch); free(b_music);
    free(b_hc_dark); free(b_hc_light); free(b_hc_shift);
    free(f_split); free(f_full); free(f_nfull); free(f_launch); free(f_music);
}

/* ---- 测试 9：96x48 光学毛玻璃盒式模糊验证（常值守恒、去 Dock 零渗色、大半径平滑度） ---- */
static void test_ambient_box_blur(void) {
    uint8_t src[160 * 64 * 4];
    uint8_t out[ICCOA_AMBIENT_W * ICCOA_AMBIENT_H * 4];

    /* 9a. 恒定色彩守恒与 BGRX -> RGBA 字节序正确转换 */
    for (int i = 0; i < 160 * 64; i++) {
        src[i * 4 + 0] = 180u; /* B */
        src[i * 4 + 1] = 120u; /* G */
        src[i * 4 + 2] = 60u;  /* R */
        src[i * 4 + 3] = 0u;   /* X */
    }
    iccoa_blur_ambient_bgrx8888(src, 160, 64, 160 * 4, 136.0f / 1664.0f, out);
    int const_bad = 0;
    for (int i = 0; i < ICCOA_AMBIENT_W * ICCOA_AMBIENT_H; i++) {
        if (out[i * 4 + 0] != 60u || out[i * 4 + 1] != 120u ||
            out[i * 4 + 2] != 180u || out[i * 4 + 3] != 255u) {
            const_bad++;
        }
    }
    EXPECT(const_bad == 0, "96x48 box blur constant-color invariance & BGRX->RGBA swap (bad=%d)", const_bad);

    /* 9b. 去左 Dock 零渗色：左 13 列涂刺眼品红 (R=255,G=0,B=255)，右侧纯青灰 (R=24,G=96,B=136) */
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 160; x++) {
            size_t o = ((size_t)y * 160u + (size_t)x) * 4u;
            if (x < 13) {
                src[o + 0] = 255u; src[o + 1] = 0u; src[o + 2] = 255u; src[o + 3] = 255u;
            } else {
                src[o + 0] = 136u; src[o + 1] = 96u; src[o + 2] = 24u; src[o + 3] = 255u;
            }
        }
    }
    iccoa_blur_ambient_bgrx8888(src, 160, 64, 160 * 4, 136.0f / 1664.0f, out);
    int max_r = 0;
    for (int i = 0; i < ICCOA_AMBIENT_W * ICCOA_AMBIENT_H; i++) {
        if ((int)out[i * 4 + 0] > max_r) max_r = (int)out[i * 4 + 0];
    }
    EXPECT(max_r <= 25, "left dock magenta must NOT bleed into 96x48 ambient blur (max_r=%d)", max_r);

    /* 9c. 阶跃边界经过 2 遍 r=6,4 盒式模糊后充分柔化且均值能量守恒 */
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 160; x++) {
            size_t o = ((size_t)y * 160u + (size_t)x) * 4u;
            uint8_t v = (x < 86) ? 20u : 220u;
            src[o + 0] = v; src[o + 1] = v; src[o + 2] = v; src[o + 3] = 255u;
        }
    }
    iccoa_blur_ambient_bgrx8888(src, 160, 64, 160 * 4, 136.0f / 1664.0f, out);
    int max_step = 0;
    long sum_l = 0;
    for (int y = 0; y < ICCOA_AMBIENT_H; y++) {
        for (int x = 0; x < ICCOA_AMBIENT_W; x++) {
            int cur_v = (int)out[(y * ICCOA_AMBIENT_W + x) * 4];
            sum_l += cur_v;
            if (x > 0) {
                int prev_v = (int)out[(y * ICCOA_AMBIENT_W + x - 1) * 4];
                int d = cur_v > prev_v ? (cur_v - prev_v) : (prev_v - cur_v);
                if (d > max_step) max_step = d;
            }
        }
    }
    int mean_l = (int)(sum_l / (ICCOA_AMBIENT_W * ICCOA_AMBIENT_H));
    EXPECT(max_step <= 20 && max_step >= 4, "2-pass r=6,4 box blur smooths 200-level step cleanly (max_step=%d)", max_step);
    EXPECT(mean_l >= 105 && mean_l <= 135, "blur conserves mean brightness (mean=%d)", mean_l);
}

/* ---- 测试 10：原车双表盘居中模式 (oem_dial) + 仅桌面态方向盘上下键切换 + 掉电记忆 ---- */
static void test_oem_dial_and_desktop_wheel_toggle(void) {
    iccoa_crop_config_t cfg;
    iccoa_crop_config_init(&cfg);
    cfg.mode = ICCOA_MODE_OEM_DIAL;
    EXPECT(strcmp(iccoa_mode_name(ICCOA_MODE_OEM_DIAL), "oem_dial") == 0, "mode_name oem_dial");
    EXPECT(cfg.safe_left_px == 400 && cfg.safe_right_px == 400, "default safe_left/right_px=400");
    EXPECT(fabsf(cfg.oem_max_stretch - 1.15f) < 1e-4f, "default oem_max_stretch=1.15");

    /* 10a. 三星 S26U 1664x736 -> 去左 Dock (u0≈0.0841) + 严格落在中间 1120x555 原车双表盘安全区 */
    iccoa_crop_result_t r;
    iccoa_crop_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, &r);
    check_uv_and_dst_bounds("oem_dial_samsung_1664x736", &r, 1920, 639);
    EXPECT(r.eff_mode == ICCOA_MODE_OEM_DIAL, "samsung oem_dial eff_mode");
    EXPECT(fabsf(r.dst_x - 400.0f) < 0.1f && fabsf(r.dst_w - 1120.0f) < 0.1f &&
           fabsf(r.dst_y - 84.0f) < 0.1f && fabsf(r.dst_h - 555.0f) < 0.1f,
           "samsung oem_dial rect=(%.1f,%.1f,%.1f,%.1f) expected (400,84,1120,555)",
           r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.u0 - 0.0841f) < 0.002f && fabsf(r.v0) < 1e-4f && fabsf(r.dv - 1.0f) < 1e-4f,
           "samsung oem_dial crops dock and keeps 100%% vertical");
    float ar_ratio = (r.scale_x > r.scale_y) ? (r.scale_x / r.scale_y) : (r.scale_y / r.scale_x);
    EXPECT(ar_ratio < 1.05f, "samsung oem_dial distortion %.3f must be < 5%%", ar_ratio);

    /* 10b. 华为 HiCar 1664x736 -> 去 136px Dock + 同样精准落在 (400,84,1120,555) */
    iccoa_crop_config_t hcfg;
    iccoa_crop_config_init_for_source(&hcfg, CL_SRC_HICAR);
    hcfg.mode = ICCOA_MODE_OEM_DIAL;
    iccoa_crop_compute(&hcfg, 1664, 736, 1920, 639, ICCOA_BRAND_HUAWEI, 0, &r);
    check_uv_and_dst_bounds("oem_dial_huawei_1664x736", &r, 1920, 639);
    EXPECT(fabsf(r.dst_x - 400.0f) < 0.1f && fabsf(r.dst_w - 1120.0f) < 0.1f &&
           fabsf(r.dst_y - 84.0f) < 0.1f && fabsf(r.dst_h - 555.0f) < 0.1f,
           "huawei oem_dial rect=(%.1f,%.1f,%.1f,%.1f)", r.dst_x, r.dst_y, r.dst_w, r.dst_h);
    EXPECT(fabsf(r.u0 - 136.0f / 1664.0f) < 0.002f, "huawei oem_dial crops 136px dock");

    /* 10c. 16:9 窄源 (1280x720) & 小米超宽源 (1920x720) 均在 oem_max_stretch=1.15 限幅内且绝不侵入左右 400px 表盘区 */
    iccoa_crop_compute(&cfg, 1280, 720, 1920, 639, ICCOA_BRAND_OPPO, 0, &r);
    check_uv_and_dst_bounds("oem_dial_oppo_1280x720", &r, 1920, 639);
    EXPECT(r.dst_x >= 399.9f && (r.dst_x + r.dst_w) <= 1520.1f && r.dst_y >= 83.9f,
           "oppo oem_dial strictly inside [400..1520]x[84..639]");
    EXPECT((r.scale_x / r.scale_y) <= 1.151f, "oppo oem_dial stretch <= 1.15");

    iccoa_crop_compute(&cfg, 1920, 720, 1920, 639, ICCOA_BRAND_XIAOMI, 0, &r);
    check_uv_and_dst_bounds("oem_dial_xiaomi_1920x720", &r, 1920, 639);
    EXPECT(r.dst_x >= 399.9f && (r.dst_x + r.dst_w) <= 1520.1f && r.dst_y >= 83.9f,
           "xiaomi oem_dial strictly inside [400..1520]x[84..639]");
    EXPECT((r.scale_y / r.scale_x) <= 1.151f, "xiaomi oem_dial stretch <= 1.15");

    /* 10d. oem_dial 下双态引擎绝不画全宽毛玻璃背景（保护左右原车数字表盘） */
    iccoa_dual_state_result_t dres;
    iccoa_dual_state_compute(&cfg, 1664, 736, 1920, 639, ICCOA_BRAND_SAMSUNG, 0, 1.0f, &dres);
    EXPECT(dres.draw_bg == 0 && dres.use_alpha_feather == 0, "oem_dial never draws full-width blur bg");
    EXPECT(fabsf(dres.fg.dst_x - 400.0f) < 0.1f && fabsf(dres.fg.dst_w - 1120.0f) < 0.1f,
           "oem_dial desktop keeps centered (400..1520) rect");

    /* 10e. 仅桌面态允许方向盘上下键切换：App 态返回 0 不改模式；桌面态返回 1 在 oem_dial <-> stretch_fill 间切换 */
    int m = ICCOA_MODE_OEM_DIAL;
    EXPECT(iccoa_wheel_toggle_layout(0, &m) == 0 && m == ICCOA_MODE_OEM_DIAL,
           "in-app wheel key must NOT toggle layout");
    EXPECT(iccoa_wheel_toggle_layout(1, &m) == 1 && m == ICCOA_MODE_STRETCH_FILL,
           "desktop wheel key toggles oem_dial -> stretch_fill");
    EXPECT(iccoa_wheel_toggle_layout(0, &m) == 0 && m == ICCOA_MODE_STRETCH_FILL,
           "in-app wheel key must NOT toggle back from stretch_fill");
    EXPECT(iccoa_wheel_toggle_layout(1, &m) == 1 && m == ICCOA_MODE_OEM_DIAL,
           "desktop wheel key toggles stretch_fill -> oem_dial");

    /* 10f. 持久化读写往返验证 */
    const char *pref_path = "test_cluster_layout_pref.tmp";
    int loaded = -1;
    EXPECT(iccoa_layout_pref_save(pref_path, ICCOA_MODE_STRETCH_FILL) == 0, "save stretch_fill pref");
    EXPECT(iccoa_layout_pref_load(pref_path, &loaded) == 0 && loaded == ICCOA_MODE_STRETCH_FILL,
           "load stretch_fill pref");
    EXPECT(iccoa_layout_pref_save(pref_path, ICCOA_MODE_OEM_DIAL) == 0, "save oem_dial pref");
    EXPECT(iccoa_layout_pref_load(pref_path, &loaded) == 0 && loaded == ICCOA_MODE_OEM_DIAL,
           "load oem_dial pref");
    remove(pref_path);
}

int main(int argc, char **argv) {
    const char *conf_path       = (argc > 1) ? argv[1] : "../iccoa_crop.conf";
    const char *fixture_dir     = (argc > 2) ? argv[2] : "fixtures";
    const char *hicar_conf_path = (argc > 3) ? argv[3] : "../hicar_crop.conf";

    test_stretch_fill_fullscreen_default();
    test_safe_fit_legacy_compat();
    test_safe_fill_and_auto_modes();
    test_profiles_and_ini(conf_path, hicar_conf_path);
    test_shm_v2_auth();
    test_real_photo_split_detector(fixture_dir);
    test_crop_left_px_and_dual_geometry();
    test_desktop_detector(fixture_dir);
    test_ambient_box_blur();
    test_oem_dial_and_desktop_wheel_toggle();

    printf("========================================\n");
    printf("test_iccoa_crop: PASS=%d FAIL=%d\n", g_pass, g_fail);
    printf("========================================\n");
    return (g_fail == 0) ? 0 : 1;
}
