/*
 * iccoa_crop.c — 途锐 CR7 长条仪表 HiCar / ICCOA 双态渲染（去 Dock + App 全宽拉伸 / 桌面 1:1 居中毛玻璃）、
 *                多品牌归一化裁剪、160x64 自动分屏/桌面探测、96x48 光学毛玻璃模糊与 1 秒热加载 INI 模块实现
 */
#include "iccoa_crop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static inline float iccoa_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int iccoa_clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float iccoa_fabsf(float v) {
    return (v < 0.0f) ? -v : v;
}

static inline int iccoa_iabs(int v) {
    return (v < 0) ? -v : v;
}

static inline int iccoa_is_space(char c) {
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static inline char iccoa_tolower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int iccoa_strcasecmp_ascii(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    while (*a && *b) {
        char ca = iccoa_tolower_ascii(*a++);
        char cb = iccoa_tolower_ascii(*b++);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    }
    return (int)(unsigned char)iccoa_tolower_ascii(*a) - (int)(unsigned char)iccoa_tolower_ascii(*b);
}

static int iccoa_parse_float(const char *s, float *out) {
    if (!s || !*s || !out) return 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) return 0;
    *out = (float)v;
    return 1;
}

static void iccoa_sanitize_roi(iccoa_roi_t *r) {
    if (!r) return;
    r->left   = iccoa_clampf(r->left,   0.0f, 0.48f);
    r->top    = iccoa_clampf(r->top,    0.0f, 0.48f);
    r->right  = iccoa_clampf(r->right,  0.0f, 0.48f);
    r->bottom = iccoa_clampf(r->bottom, 0.0f, 0.48f);
    if (r->left + r->right > 0.90f) {
        float excess = (r->left + r->right) - 0.90f;
        r->right = (r->right > excess) ? (r->right - excess) : 0.0f;
        if (r->left + r->right > 0.90f) r->left = 0.90f - r->right;
    }
    if (r->top + r->bottom > 0.90f) {
        float excess = (r->top + r->bottom) - 0.90f;
        r->bottom = (r->bottom > excess) ? (r->bottom - excess) : 0.0f;
        if (r->top + r->bottom > 0.90f) r->top = 0.90f - r->bottom;
    }
    r->src_ax       = iccoa_clampf(r->src_ax, 0.10f, 0.90f);
    r->src_ay       = iccoa_clampf(r->src_ay, 0.10f, 0.90f);
    r->zoom         = iccoa_clampf(r->zoom,   0.50f, 2.50f);
    r->crop_left_px = iccoa_clampi(r->crop_left_px, 0, 600);
}

/* 9 套内置品牌归一化预设（对齐实测表：ICCOA 通用默认 138px、三星 S26U 亚像素标定、华为 HiCar [huawei] 默认 136px） */
static const iccoa_brand_profile_t k_default_profiles[ICCOA_BRAND_COUNT] = {
    /* 0: generic (ICCOA 通用预设，默认 crop_left_px=138 去左侧 Dock) */
    {
        "generic",
        /* full  */ { 0.0850f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f, 138 },
        /* split */ { 0.0900f, 0.0300f, 0.3000f, 0.0300f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 1: samsung (三星 S26U CarLink 实测：左 Dock 140/1664=0.0841，分屏地图卡 1080x692, src_ay=0.689) */
    {
        "samsung",
        /* full  */ { 0.0841f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.689f, 1.00f,   0 },
        /* split */ { 0.0841f, 0.0299f, 0.2668f, 0.0299f, 0.500f, 0.689f, 1.00f,   0 }
    },
    /* 2: xiaomi (小米/红米 CarWith 2.x/3.x) */
    {
        "xiaomi",
        /* full  */ { 0.0850f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0820f, 0.0250f, 0.3200f, 0.0250f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 3: oppo (OPPO / 一加 / 真我 Car+) */
    {
        "oppo",
        /* full  */ { 0.0900f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0850f, 0.0300f, 0.3000f, 0.0300f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 4: vivo (vivo / iQOO Jovi InCar) */
    {
        "vivo",
        /* full  */ { 0.0850f, 0.0000f, 0.0000f, 0.0200f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0880f, 0.0300f, 0.3100f, 0.0300f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 5: honor (荣耀车联 ICCOA / HiCar 兼容模式) */
    {
        "honor",
        /* full  */ { 0.0850f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0850f, 0.0300f, 0.3000f, 0.0300f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 6: meizu (魅族 Flyme Link ICCOA 模式) */
    {
        "meizu",
        /* full  */ { 0.0850f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0850f, 0.0300f, 0.3000f, 0.0300f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 7: fullscreen (无 Dock 纯地图/独立副屏流零裁剪直出) */
    {
        "fullscreen",
        /* full  */ { 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 },
        /* split */ { 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f,   0 }
    },
    /* 8: huawei (华为 HiCar 宽屏 1664x736 dpi=260 标定：左 Dock 136px / 0.0820) */
    {
        "huawei",
        /* full  */ { 0.0820f, 0.0000f, 0.0000f, 0.0000f, 0.500f, 0.680f, 1.00f, 136 },
        /* split */ { 0.0820f, 0.0300f, 0.2800f, 0.0300f, 0.500f, 0.680f, 1.00f, 136 }
    }
};

static void iccoa_crop_set_defaults_only(iccoa_crop_config_t *cfg, int source_type) {
    cfg->source_type          = (source_type == CL_SRC_HICAR) ? CL_SRC_HICAR : CL_SRC_ICCOA;
    cfg->mode                 = ICCOA_MODE_STRETCH_FILL;
    cfg->layout               = ICCOA_LAYOUT_FULLSCREEN;
    cfg->auto_split_detect    = 0;
    cfg->auto_fill_min_ar     = 1.75f;
    cfg->dst_anchor_x         = 0.500f;
    cfg->dst_anchor_y         = 480.0f / 639.0f; /* 0.751174 -> y=480 避开 y=0..84 顶栏与 y=580..639 底标 */
    cfg->safe_top_px          = 84;
    cfg->safe_bottom_px       = 0;
    cfg->safe_left_px         = 400;
    cfg->safe_right_px        = 400;
    cfg->fit_max_stretch      = 1.00f;
    cfg->oem_max_stretch      = 1.15f;
    cfg->stretch_max_ratio    = 1.80f;
    cfg->card_radius_px       = 0.0f;
    cfg->keep_dock            = 0;
    cfg->crop_left_px         = 0; /* 0=跟随品牌预设 ([huawei]=136, [generic]=138, [samsung]=0.0841) */
    cfg->feather_px           = 0.0f;
    cfg->feather_v_trim       = 0.14f;
    cfg->force_brand          = -1;

    /* cluster v1.8 双态默认配置（旧配置缺省自动生效） */
    cfg->dual_state_mode      = ICCOA_DUAL_AUTO;
    cfg->desktop_bg_style     = ICCOA_BG_BLUR_FILL;
    cfg->desktop_feather_px   = 56.0f;
    cfg->transition_ms        = 300;
    cfg->desktop_detect_scope = ICCOA_SCOPE_ICON_ONLY;
    cfg->desktop_bg_darken    = 0.22f;
    cfg->desktop_bg_zoom      = 1.08f;

    memcpy(cfg->profiles, k_default_profiles, sizeof(k_default_profiles));
}

void iccoa_crop_config_init_for_source(iccoa_crop_config_t *cfg, int source_type) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    iccoa_crop_set_defaults_only(cfg, source_type);
    cfg->active_path_idx = -1;
}

void iccoa_crop_config_init(iccoa_crop_config_t *cfg) {
    iccoa_crop_config_init_for_source(cfg, CL_SRC_ICCOA);
}

int iccoa_map_source_brand(int source_type, int raw_brand_id) {
    if (source_type == CL_SRC_HICAR) {
        if (raw_brand_id == 2) return ICCOA_BRAND_HONOR;
        if (raw_brand_id == 7) return ICCOA_BRAND_FULLSCREEN;
        return ICCOA_BRAND_HUAWEI;
    }
    if (raw_brand_id >= 0 && raw_brand_id < ICCOA_BRAND_COUNT) {
        return raw_brand_id;
    }
    return ICCOA_BRAND_GENERIC;
}

const char *iccoa_brand_name(int brand_id) {
    if (brand_id < 0 || brand_id >= ICCOA_BRAND_COUNT) return k_default_profiles[0].name;
    return k_default_profiles[brand_id].name;
}

const char *iccoa_mode_name(int mode) {
    switch (mode) {
    case ICCOA_MODE_STRETCH_FILL:   return "stretch_fill";
    case ICCOA_MODE_OEM_DIAL:       return "oem_dial";
    case ICCOA_MODE_SAFE_FIT:       return "safe_fit";
    case ICCOA_MODE_ASPECT_FILL:    return "safe_fill";
    case ICCOA_MODE_CENTER_FEATHER: return "center_feather";
    case ICCOA_MODE_AUTO:           return "auto";
    default:                        return "unknown";
    }
}

const char *iccoa_dual_mode_name(int dual_mode) {
    switch (dual_mode) {
    case ICCOA_DUAL_AUTO:           return "auto";
    case ICCOA_DUAL_ALWAYS_APP:     return "always_app";
    case ICCOA_DUAL_ALWAYS_DESKTOP: return "always_desktop";
    default:                        return "auto";
    }
}

const char *iccoa_bg_style_name(int bg_style) {
    switch (bg_style) {
    case ICCOA_BG_BLUR_FILL: return "blur_fill";
    case ICCOA_BG_BLACK:     return "black";
    default:                 return "blur_fill";
    }
}

const char *iccoa_detect_scope_name(int scope) {
    switch (scope) {
    case ICCOA_SCOPE_ICON_ONLY:      return "icon_only";
    case ICCOA_SCOPE_ICON_AND_CARDS: return "icon_and_cards";
    default:                         return "icon_only";
    }
}

int iccoa_brand_from_name(const char *name) {
    if (!name || !*name) return -1;
    for (int i = 0; i < ICCOA_BRAND_COUNT; i++) {
        if (iccoa_strcasecmp_ascii(name, k_default_profiles[i].name) == 0) return i;
    }
    if (iccoa_strcasecmp_ascii(name, "oneplus") == 0 ||
        iccoa_strcasecmp_ascii(name, "realme") == 0) {
        return ICCOA_BRAND_OPPO;
    }
    if (iccoa_strcasecmp_ascii(name, "redmi") == 0) return ICCOA_BRAND_XIAOMI;
    if (iccoa_strcasecmp_ascii(name, "iqoo") == 0) return ICCOA_BRAND_VIVO;
    if (iccoa_strcasecmp_ascii(name, "hicar") == 0 ||
        iccoa_strcasecmp_ascii(name, "harmony") == 0 ||
        iccoa_strcasecmp_ascii(name, "harmonyos") == 0) {
        return ICCOA_BRAND_HUAWEI;
    }
    return -1;
}

static void iccoa_apply_roi_kv(iccoa_roi_t *roi, const char *key, const char *val) {
    if (!roi || !key || !val) return;
    if (iccoa_strcasecmp_ascii(key, "crop_left_px") == 0) {
        roi->crop_left_px = iccoa_clampi(atoi(val), 0, 600);
        iccoa_sanitize_roi(roi);
        return;
    }
    float fv = 0.0f;
    if (!iccoa_parse_float(val, &fv)) return;
    if (iccoa_strcasecmp_ascii(key, "roi_left") == 0)          roi->left   = fv;
    else if (iccoa_strcasecmp_ascii(key, "roi_top") == 0)      roi->top    = fv;
    else if (iccoa_strcasecmp_ascii(key, "roi_right") == 0)    roi->right  = fv;
    else if (iccoa_strcasecmp_ascii(key, "roi_bottom") == 0)   roi->bottom = fv;
    else if (iccoa_strcasecmp_ascii(key, "src_anchor_x") == 0) roi->src_ax = fv;
    else if (iccoa_strcasecmp_ascii(key, "src_anchor_y") == 0) roi->src_ay = fv;
    else if (iccoa_strcasecmp_ascii(key, "zoom") == 0)         roi->zoom   = fv;
    iccoa_sanitize_roi(roi);
}

int iccoa_crop_parse_ini_text(iccoa_crop_config_t *cfg, const char *text) {
    if (!cfg || !text) return -1;

    /* cur_section: -1=global, 0..8=brand full, 100..108=brand split */
    int cur_sec = -1;
    const char *p = text;

    while (*p) {
        char line[256];
        size_t len = 0;
        while (*p && *p != '\n' && *p != '\r') {
            if (len + 1 < sizeof(line)) line[len++] = *p;
            p++;
        }
        while (*p == '\r' || *p == '\n') p++;
        line[len] = '\0';

        /* 去除行内 # 或 ; 注释 */
        for (size_t i = 0; i < len; i++) {
            if (line[i] == '#' || line[i] == ';') {
                line[i] = '\0';
                len = i;
                break;
            }
        }

        char *s = line;
        while (*s && iccoa_is_space(*s)) s++;
        size_t slen = strlen(s);
        while (slen > 0 && iccoa_is_space(s[slen - 1])) s[--slen] = '\0';
        if (slen == 0) continue;

        /* 段头 [section] */
        if (s[0] == '[' && s[slen - 1] == ']') {
            s[slen - 1] = '\0';
            char *sec = s + 1;
            while (*sec && iccoa_is_space(*sec)) sec++;
            size_t seclen = strlen(sec);
            while (seclen > 0 && iccoa_is_space(sec[seclen - 1])) sec[--seclen] = '\0';

            if (iccoa_strcasecmp_ascii(sec, "global") == 0) {
                cur_sec = -1;
            } else {
                int is_split_sec = 0;
                char base[64];
                size_t bl = seclen < sizeof(base) - 1 ? seclen : sizeof(base) - 1;
                memcpy(base, sec, bl);
                base[bl] = '\0';
                if (bl > 6 && (iccoa_strcasecmp_ascii(base + bl - 6, "_split") == 0 ||
                               iccoa_strcasecmp_ascii(base + bl - 6, ".split") == 0)) {
                    base[bl - 6] = '\0';
                    is_split_sec = 1;
                }
                int bid = iccoa_brand_from_name(base);
                if (bid >= 0 && bid < ICCOA_BRAND_COUNT) {
                    cur_sec = is_split_sec ? (100 + bid) : bid;
                } else {
                    cur_sec = -2; /* 未知段跳过 */
                }
            }
            continue;
        }

        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = s;
        char *val = eq + 1;
        while (*key && iccoa_is_space(*key)) key++;
        size_t kl = strlen(key);
        while (kl > 0 && iccoa_is_space(key[kl - 1])) key[--kl] = '\0';
        while (*val && iccoa_is_space(*val)) val++;
        size_t vl = strlen(val);
        while (vl > 0 && iccoa_is_space(val[vl - 1])) val[--vl] = '\0';
        if (kl == 0 || vl == 0) continue;

        if (cur_sec == -1) {
            float fv = 0.0f;
            if (iccoa_strcasecmp_ascii(key, "mode") == 0) {
                if (iccoa_strcasecmp_ascii(val, "stretch_fill") == 0 ||
                    iccoa_strcasecmp_ascii(val, "fullscreen_stretch") == 0 ||
                    iccoa_strcasecmp_ascii(val, "smart_stretch") == 0 ||
                    iccoa_strcasecmp_ascii(val, "fullscreen") == 0 ||
                    iccoa_strcasecmp_ascii(val, "stretch") == 0) cfg->mode = ICCOA_MODE_STRETCH_FILL;
                else if (iccoa_strcasecmp_ascii(val, "oem_dial") == 0 ||
                         iccoa_strcasecmp_ascii(val, "oem_center") == 0 ||
                         iccoa_strcasecmp_ascii(val, "oem") == 0 ||
                         iccoa_strcasecmp_ascii(val, "dial") == 0) cfg->mode = ICCOA_MODE_OEM_DIAL;
                else if (iccoa_strcasecmp_ascii(val, "safe_fit") == 0 ||
                         iccoa_strcasecmp_ascii(val, "fit") == 0) cfg->mode = ICCOA_MODE_SAFE_FIT;
                else if (iccoa_strcasecmp_ascii(val, "safe_fill") == 0 ||
                         iccoa_strcasecmp_ascii(val, "aspect_fill") == 0 ||
                         iccoa_strcasecmp_ascii(val, "fill") == 0) cfg->mode = ICCOA_MODE_ASPECT_FILL;
                else if (iccoa_strcasecmp_ascii(val, "center_feather") == 0 ||
                         iccoa_strcasecmp_ascii(val, "feather") == 0) cfg->mode = ICCOA_MODE_CENTER_FEATHER;
                else if (iccoa_strcasecmp_ascii(val, "auto") == 0) cfg->mode = ICCOA_MODE_AUTO;
            } else if (iccoa_strcasecmp_ascii(key, "layout") == 0) {
                if (iccoa_strcasecmp_ascii(val, "auto") == 0) cfg->layout = ICCOA_LAYOUT_AUTO;
                else if (iccoa_strcasecmp_ascii(val, "fullscreen") == 0 ||
                         iccoa_strcasecmp_ascii(val, "full") == 0) cfg->layout = ICCOA_LAYOUT_FULLSCREEN;
                else if (iccoa_strcasecmp_ascii(val, "split") == 0) cfg->layout = ICCOA_LAYOUT_SPLIT;
            } else if (iccoa_strcasecmp_ascii(key, "auto_split_detect") == 0) {
                cfg->auto_split_detect = (atoi(val) != 0 || iccoa_strcasecmp_ascii(val, "true") == 0) ? 1 : 0;
            } else if (iccoa_strcasecmp_ascii(key, "auto_fill_min_ar") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->auto_fill_min_ar = iccoa_clampf(fv, 1.00f, 4.00f);
            } else if (iccoa_strcasecmp_ascii(key, "dst_anchor_x") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->dst_anchor_x = iccoa_clampf(fv, 0.10f, 0.90f);
            } else if (iccoa_strcasecmp_ascii(key, "dst_anchor_y") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->dst_anchor_y = iccoa_clampf(fv, 0.10f, 0.95f);
            } else if (iccoa_strcasecmp_ascii(key, "safe_top_px") == 0) {
                cfg->safe_top_px = iccoa_clampi(atoi(val), 0, 200);
            } else if (iccoa_strcasecmp_ascii(key, "safe_bottom_px") == 0) {
                cfg->safe_bottom_px = iccoa_clampi(atoi(val), 0, 120);
            } else if (iccoa_strcasecmp_ascii(key, "safe_left_px") == 0) {
                cfg->safe_left_px = iccoa_clampi(atoi(val), 0, 700);
            } else if (iccoa_strcasecmp_ascii(key, "safe_right_px") == 0) {
                cfg->safe_right_px = iccoa_clampi(atoi(val), 0, 700);
            } else if (iccoa_strcasecmp_ascii(key, "fit_max_stretch") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->fit_max_stretch = iccoa_clampf(fv, 1.00f, 1.25f);
            } else if (iccoa_strcasecmp_ascii(key, "oem_max_stretch") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->oem_max_stretch = iccoa_clampf(fv, 1.00f, 1.35f);
            } else if (iccoa_strcasecmp_ascii(key, "stretch_max_ratio") == 0 && iccoa_parse_float(val, &fv)) {
                if (fv <= 0.0f) cfg->stretch_max_ratio = 0.0f;
                else cfg->stretch_max_ratio = iccoa_clampf(fv, 1.00f, 4.00f);
            } else if (iccoa_strcasecmp_ascii(key, "card_radius_px") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->card_radius_px = iccoa_clampf(fv, 0.0f, 32.0f);
            } else if (iccoa_strcasecmp_ascii(key, "keep_dock") == 0) {
                cfg->keep_dock = (atoi(val) != 0 || iccoa_strcasecmp_ascii(val, "true") == 0) ? 1 : 0;
            } else if (iccoa_strcasecmp_ascii(key, "crop_left_px") == 0) {
                cfg->crop_left_px = iccoa_clampi(atoi(val), 0, 600);
            } else if (iccoa_strcasecmp_ascii(key, "feather_px") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->feather_px = iccoa_clampf(fv, 0.0f, 300.0f);
            } else if (iccoa_strcasecmp_ascii(key, "feather_v_trim") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->feather_v_trim = iccoa_clampf(fv, 0.0f, 0.45f);
            } else if (iccoa_strcasecmp_ascii(key, "dual_state_mode") == 0) {
                if (iccoa_strcasecmp_ascii(val, "auto") == 0) {
                    cfg->dual_state_mode = ICCOA_DUAL_AUTO;
                } else if (iccoa_strcasecmp_ascii(val, "always_app") == 0 ||
                           iccoa_strcasecmp_ascii(val, "app") == 0 ||
                           iccoa_strcasecmp_ascii(val, "full") == 0 ||
                           iccoa_strcasecmp_ascii(val, "stretch") == 0) {
                    cfg->dual_state_mode = ICCOA_DUAL_ALWAYS_APP;
                } else if (iccoa_strcasecmp_ascii(val, "always_desktop") == 0 ||
                           iccoa_strcasecmp_ascii(val, "desktop") == 0 ||
                           iccoa_strcasecmp_ascii(val, "center") == 0 ||
                           iccoa_strcasecmp_ascii(val, "blur") == 0) {
                    cfg->dual_state_mode = ICCOA_DUAL_ALWAYS_DESKTOP;
                }
            } else if (iccoa_strcasecmp_ascii(key, "desktop_bg_style") == 0) {
                if (iccoa_strcasecmp_ascii(val, "blur_fill") == 0 ||
                    iccoa_strcasecmp_ascii(val, "blur") == 0) {
                    cfg->desktop_bg_style = ICCOA_BG_BLUR_FILL;
                } else if (iccoa_strcasecmp_ascii(val, "black") == 0 ||
                           iccoa_strcasecmp_ascii(val, "none") == 0 ||
                           iccoa_strcasecmp_ascii(val, "off") == 0) {
                    cfg->desktop_bg_style = ICCOA_BG_BLACK;
                }
            } else if (iccoa_strcasecmp_ascii(key, "desktop_feather_px") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->desktop_feather_px = iccoa_clampf(fv, 0.0f, 200.0f);
            } else if (iccoa_strcasecmp_ascii(key, "transition_ms") == 0) {
                cfg->transition_ms = iccoa_clampi(atoi(val), 0, 2000);
            } else if (iccoa_strcasecmp_ascii(key, "desktop_detect_scope") == 0) {
                if (iccoa_strcasecmp_ascii(val, "icon_only") == 0 ||
                    iccoa_strcasecmp_ascii(val, "icons") == 0) {
                    cfg->desktop_detect_scope = ICCOA_SCOPE_ICON_ONLY;
                } else if (iccoa_strcasecmp_ascii(val, "icon_and_cards") == 0 ||
                           iccoa_strcasecmp_ascii(val, "cards") == 0 ||
                           iccoa_strcasecmp_ascii(val, "all") == 0) {
                    cfg->desktop_detect_scope = ICCOA_SCOPE_ICON_AND_CARDS;
                }
            } else if (iccoa_strcasecmp_ascii(key, "desktop_bg_darken") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->desktop_bg_darken = iccoa_clampf(fv, 0.0f, 0.85f);
            } else if (iccoa_strcasecmp_ascii(key, "desktop_bg_zoom") == 0 && iccoa_parse_float(val, &fv)) {
                cfg->desktop_bg_zoom = iccoa_clampf(fv, 1.00f, 1.40f);
            } else if (iccoa_strcasecmp_ascii(key, "brand") == 0 ||
                       iccoa_strcasecmp_ascii(key, "force_brand") == 0) {
                if (iccoa_strcasecmp_ascii(val, "auto") == 0) {
                    cfg->force_brand = -1;
                } else {
                    int bid = iccoa_brand_from_name(val);
                    if (bid >= 0) {
                        cfg->force_brand = bid;
                    } else if (val[0] >= '0' && val[0] <= '8' && val[1] == '\0') {
                        cfg->force_brand = (int)(val[0] - '0');
                    }
                }
            }
        } else if (cur_sec >= 0 && cur_sec < ICCOA_BRAND_COUNT) {
            if (strncmp(key, "split_", 6) == 0 || strncmp(key, "SPLIT_", 6) == 0) {
                iccoa_apply_roi_kv(&cfg->profiles[cur_sec].split, key + 6, val);
            } else {
                iccoa_apply_roi_kv(&cfg->profiles[cur_sec].full, key, val);
            }
        } else if (cur_sec >= 100 && cur_sec < 100 + ICCOA_BRAND_COUNT) {
            iccoa_apply_roi_kv(&cfg->profiles[cur_sec - 100].split, key, val);
        }
    }
    return 0;
}

int iccoa_crop_load_file(iccoa_crop_config_t *cfg, const char *path) {
    if (!cfg || !path || !*path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *buf = (char *)malloc(16385u);
    if (!buf) {
        fclose(f);
        return -1;
    }
    size_t n = fread(buf, 1, 16384u, f);
    fclose(f);
    buf[n] = '\0';

    iccoa_crop_config_t tmp = *cfg;
    iccoa_crop_set_defaults_only(&tmp, cfg->source_type);
    int rc = iccoa_crop_parse_ini_text(&tmp, buf);
    free(buf);
    if (rc == 0) {
        tmp.reload_gen = cfg->reload_gen + 1u;
        *cfg = tmp;
    }
    return rc;
}

int iccoa_crop_poll_config_for_source(iccoa_crop_config_t *cfg, int source_type, uint64_t now_ms) {
    static const char *k_iccoa_paths[2] = {
        "/tmp/iccoa_crop.conf",
        "/mnt/app/eso/bin/apps/cluster/iccoa_crop.conf"
    };
    static const char *k_hicar_paths[4] = {
        "/tmp/hicar_crop.conf",
        "/mnt/app/eso/bin/apps/touareg_hicar/hicar_crop.conf",
        "/mnt/app/eso/bin/apps/cluster/hicar_crop.conf",
        "/mnt/app/eso/bin/apps/cluster/iccoa_crop.conf"
    };
    if (!cfg) return 0;

    int norm_src = (source_type == CL_SRC_HICAR) ? CL_SRC_HICAR : CL_SRC_ICCOA;
    int src_changed = (cfg->source_type != norm_src) ? 1 : 0;
    if (src_changed) {
        iccoa_crop_set_defaults_only(cfg, norm_src);
        cfg->active_path_idx = -1;
        cfg->last_mtime = 0;
        cfg->last_size = 0;
        cfg->last_poll_ms = 0ULL;
    }

    if (!src_changed && cfg->last_poll_ms != 0ULL && now_ms >= cfg->last_poll_ms &&
        (now_ms - cfg->last_poll_ms) < 1000ULL) {
        return 0;
    }
    cfg->last_poll_ms = now_ms;

    const char *const *paths = (norm_src == CL_SRC_HICAR) ? k_hicar_paths : k_iccoa_paths;
    int npaths = (norm_src == CL_SRC_HICAR) ? 4 : 2;

    int found_idx = -1;
    struct stat st;
    memset(&st, 0, sizeof(st));
    for (int i = 0; i < npaths; i++) {
        if (stat(paths[i], &st) == 0 && st.st_size > 0) {
            found_idx = i;
            break;
        }
    }

    if (found_idx < 0) {
        if (cfg->active_path_idx != -1 || src_changed) {
            iccoa_crop_set_defaults_only(cfg, norm_src);
            cfg->active_path_idx = -1;
            cfg->last_mtime = 0;
            cfg->last_size = 0;
            cfg->reload_gen++;
            return 1;
        }
        return 0;
    }

    int64_t mt = (int64_t)st.st_mtime;
    int64_t sz = (int64_t)st.st_size;
    if (src_changed || found_idx != cfg->active_path_idx || mt != cfg->last_mtime || sz != cfg->last_size) {
        if (iccoa_crop_load_file(cfg, paths[found_idx]) == 0) {
            cfg->active_path_idx = found_idx;
            cfg->last_mtime = mt;
            cfg->last_size = sz;
            return 1;
        }
    }
    return src_changed ? 1 : 0;
}

int iccoa_crop_poll_config(iccoa_crop_config_t *cfg, uint64_t now_ms) {
    if (!cfg) return 0;
    return iccoa_crop_poll_config_for_source(cfg, cfg->source_type, now_ms);
}

static int iccoa_resolve_effective_brand(const iccoa_crop_config_t *cfg, int brand_id) {
    if (!cfg) return iccoa_map_source_brand(CL_SRC_ICCOA, brand_id);
    if (cfg->force_brand >= 0 && cfg->force_brand < ICCOA_BRAND_COUNT) {
        return cfg->force_brand;
    }
    return iccoa_map_source_brand(cfg->source_type, brand_id);
}

static float iccoa_resolve_left_crop(const iccoa_crop_config_t *cfg,
                                     const iccoa_roi_t *roi,
                                     int eff_brand,
                                     int src_w) {
    if (!roi || src_w <= 0) return 0.0f;
    if ((cfg && cfg->keep_dock) || eff_brand == ICCOA_BRAND_FULLSCREEN) {
        return 0.0f;
    }
    if (cfg && cfg->crop_left_px > 0) {
        return iccoa_clampf((float)cfg->crop_left_px / (float)src_w, 0.0f, 0.48f);
    }
    if (roi->crop_left_px > 0) {
        return iccoa_clampf((float)roi->crop_left_px / (float)src_w, 0.0f, 0.48f);
    }
    return iccoa_clampf(roi->left, 0.0f, 0.48f);
}

void iccoa_crop_compute(const iccoa_crop_config_t *cfg,
                        int src_w, int src_h,
                        int win_w, int win_h,
                        int brand_id, int detected_split,
                        iccoa_crop_result_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->du = 1.0f;
    out->dv = 1.0f;
    out->dst_w = (float)(win_w > 0 ? win_w : 1920);
    out->dst_h = (float)(win_h > 0 ? win_h : 639);
    out->feather[1] = 1.0f;
    out->scale   = 1.0f;
    out->scale_x = 1.0f;
    out->scale_y = 1.0f;

    if (src_w <= 0 || src_h <= 0 || win_w <= 0 || win_h <= 0) return;

    iccoa_crop_config_t def_cfg;
    if (!cfg) {
        iccoa_crop_config_init(&def_cfg);
        cfg = &def_cfg;
    }

    int bid = iccoa_resolve_effective_brand(cfg, brand_id);

    int use_split = 0;
    if (bid == ICCOA_BRAND_FULLSCREEN) {
        use_split = 0;
    } else if (cfg->layout == ICCOA_LAYOUT_FULLSCREEN) {
        use_split = 0;
    } else if (cfg->layout == ICCOA_LAYOUT_SPLIT) {
        use_split = 1;
    } else {
        use_split = (cfg->auto_split_detect && detected_split) ? 1 : 0;
    }

    iccoa_roi_t roi = use_split ? cfg->profiles[bid].split : cfg->profiles[bid].full;
    roi.left = iccoa_resolve_left_crop(cfg, &roi, bid, src_w);
    if (cfg->mode == ICCOA_MODE_SAFE_FIT || cfg->mode == ICCOA_MODE_OEM_DIAL) {
        /* safe_fit / oem_dial 全场景强制保留 100% 完整垂直画面 (v=0..1, 0% 切头切尾) */
        roi.top    = 0.0f;
        roi.bottom = 0.0f;
    }
    iccoa_sanitize_roi(&roi);

    float fsrc_w = (float)src_w;
    float fsrc_h = (float)src_h;
    float fwin_w = (float)win_w;
    float fwin_h = (float)win_h;

    float roi_x0 = roi.left * fsrc_w;
    float roi_y0 = roi.top  * fsrc_h;
    float roi_w  = (1.0f - roi.left - roi.right)  * fsrc_w;
    float roi_h  = (1.0f - roi.top  - roi.bottom) * fsrc_h;
    if (roi_w < 16.0f) roi_w = 16.0f;
    if (roi_h < 16.0f) roi_h = 16.0f;
    float roi_ar = roi_w / roi_h;

    /* 统一计算可见安全绘制区（所有模式尊重 safe_top_px，绝不误画进 FPK 顶栏黑条） */
    float top_y   = iccoa_clampf((float)cfg->safe_top_px, 0.0f, fwin_h * 0.40f);
    float bot_pad = iccoa_clampf((float)cfg->safe_bottom_px, 0.0f, fwin_h * 0.30f);
    float safe_h_full    = fwin_h - top_y;           /* 639 - 84 = 555px */
    float safe_h_bounded = fwin_h - top_y - bot_pad; /* 默认 555px */
    if (safe_h_full    < 64.0f) safe_h_full    = fwin_h;
    if (safe_h_bounded < 64.0f) safe_h_bounded = safe_h_full;

    int eff_mode = cfg->mode;
    if (eff_mode == ICCOA_MODE_AUTO) {
        eff_mode = (roi_ar >= cfg->auto_fill_min_ar) ? ICCOA_MODE_ASPECT_FILL : ICCOA_MODE_STRETCH_FILL;
    }

    float S = 1.0f, sx = 1.0f, sy = 1.0f;
    float dst_x = 0.0f, dst_y = top_y, dst_w = fwin_w, dst_h = safe_h_full;
    float feather_uv = 0.0f;
    float radius_px  = 0.0f;
    float sample_w = roi_w, sample_h = roi_h;
    float u_px = roi_x0, v_px = roi_y0;

    float car_src_x = roi_x0 + roi.src_ax * roi_w;
    float car_src_y = roi_y0 + roi.src_ay * roi_h;

    if (eff_mode == ICCOA_MODE_STRETCH_FILL) {
        dst_x = 0.0f;
        dst_y = top_y;
        dst_w = fwin_w;
        dst_h = safe_h_bounded;
        float dst_ar = dst_w / dst_h;
        float base_w = roi_w / roi.zoom;
        float base_h = roi_h / roi.zoom;
        if (base_w > roi_w) base_w = roi_w;
        if (base_h > roi_h) base_h = roi_h;
        if (base_w < 16.0f) base_w = 16.0f;
        if (base_h < 16.0f) base_h = 16.0f;

        sample_w = base_w;
        sample_h = base_h;
        if (cfg->stretch_max_ratio >= 0.5f) {
            float max_r = iccoa_clampf(cfg->stretch_max_ratio, 1.00f, 4.00f);
            float base_ar = base_w / base_h;
            if (dst_ar > base_ar * max_r) {
                sample_w = base_w;
                sample_h = (base_w * max_r) / dst_ar;
                if (sample_h > base_h) sample_h = base_h;
                if (sample_h < 16.0f)  sample_h = 16.0f;
            } else if (base_ar > dst_ar * max_r) {
                sample_h = base_h;
                sample_w = base_h * dst_ar * max_r;
                if (sample_w > base_w) sample_w = base_w;
                if (sample_w < 16.0f)  sample_w = 16.0f;
            }
        }

        float u_max = roi_x0 + roi_w - sample_w;
        float v_max = roi_y0 + roi_h - sample_h;
        if (u_max < roi_x0) u_max = roi_x0;
        if (v_max < roi_y0) v_max = roi_y0;

        if (use_split) {
            float local_anchor_y = iccoa_clampf((cfg->dst_anchor_y * fwin_h - top_y) / dst_h, 0.15f, 0.90f);
            u_px = iccoa_clampf(car_src_x - cfg->dst_anchor_x * sample_w, roi_x0, u_max);
            v_px = iccoa_clampf(car_src_y - local_anchor_y * sample_h, roi_y0, v_max);
        } else {
            u_px = iccoa_clampf(roi_x0 + (roi_w - sample_w) * 0.5f, roi_x0, u_max);
            v_px = iccoa_clampf(roi_y0 + (roi_h - sample_h) * 0.5f, roi_y0, v_max);
        }

        sx = dst_w / sample_w;
        sy = dst_h / sample_h;
        S  = sy;
        feather_uv = 0.0f;
        radius_px  = 0.0f;
    } else if (eff_mode == ICCOA_MODE_OEM_DIAL) {
        /* 原车双表盘居中模式：去左 Dock，左右留出 safe_left_px / safe_right_px 给原车数字仪表，
         * 在中间视口内按 <= oem_max_stretch (默认 1.15) 做轻微拉伸铺满，无裁剪、几乎零畸变。 */
        float left_pad  = iccoa_clampf((float)cfg->safe_left_px, 0.0f, fwin_w * 0.40f);
        float right_pad = iccoa_clampf((float)cfg->safe_right_px, 0.0f, fwin_w * 0.40f);
        float box_w     = fwin_w - left_pad - right_pad;
        if (box_w < 128.0f) {
            box_w = fwin_w * 0.50f;
            left_pad = (fwin_w - box_w) * 0.5f;
        }
        float box_h  = safe_h_bounded;
        float box_ar = box_w / box_h;
        float max_st = iccoa_clampf(cfg->oem_max_stretch, 1.00f, 1.35f);

        if (roi_ar <= box_ar) {
            /* 源比中间窗略窄：贴满高度，水平温和拉伸不超过 max_st */
            dst_h = box_h;
            float ideal_w = box_h * roi_ar;
            float max_w   = ideal_w * max_st;
            dst_w = (box_w <= max_w) ? box_w : max_w;
        } else {
            /* 源比中间窗略宽（如三星去 Dock 2.07 vs 2.02，仅差 2.6%）：贴满宽度，垂直温和拉伸不超过 max_st */
            dst_w = box_w;
            float ideal_h = box_w / roi_ar;
            float max_h   = ideal_h * max_st;
            dst_h = (box_h <= max_h) ? box_h : max_h;
        }
        dst_x = left_pad + (box_w - dst_w) * 0.5f;
        dst_y = top_y + (box_h - dst_h) * 0.5f;
        sample_w = roi_w;
        sample_h = roi_h;
        u_px     = roi_x0;
        v_px     = roi_y0;
        sx       = dst_w / sample_w;
        sy       = dst_h / sample_h;
        S        = sy;
        feather_uv = 0.0f;
        radius_px  = 0.0f;
    } else if (eff_mode == ICCOA_MODE_SAFE_FIT) {
        float s_fit = fwin_w / roi_w;
        float s_h   = safe_h_bounded / roi_h;
        if (s_h < s_fit) s_fit = s_h;
        float max_st = iccoa_clampf(cfg->fit_max_stretch, 1.00f, 1.25f);
        sx = s_fit * max_st;
        if (roi_w * sx > fwin_w) sx = fwin_w / roi_w;
        sy = s_fit;
        S  = sy;
        dst_w = roi_w * sx;
        dst_h = roi_h * sy;
        dst_x = (fwin_w - dst_w) * 0.5f;
        dst_y = top_y + (safe_h_bounded - dst_h) * 0.5f;
        sample_w   = roi_w;
        sample_h   = roi_h;
        u_px       = roi_x0;
        v_px       = roi_y0;
        feather_uv = 0.0f;
        radius_px  = iccoa_clampf(cfg->card_radius_px, 0.0f, 32.0f);
    } else if (eff_mode == ICCOA_MODE_ASPECT_FILL) {
        S = (fwin_w / roi_w) * roi.zoom;
        float s_min_w = fwin_w / roi_w;
        float s_min_h = safe_h_full / roi_h;
        float s_min = (s_min_w > s_min_h) ? s_min_w : s_min_h;
        if (S < s_min) S = s_min;
        sx = S;
        sy = S;
        dst_x = 0.0f;
        dst_y = top_y;
        dst_w = fwin_w;
        dst_h = safe_h_full;
        feather_uv = 0.0f;
        radius_px  = 0.0f;
    } else {
        eff_mode = ICCOA_MODE_CENTER_FEATHER;
        float v_trim = iccoa_clampf(cfg->feather_v_trim, 0.0f, 0.45f);
        float kept_h = roi_h * (1.0f - v_trim);
        if (kept_h < 16.0f) kept_h = roi_h;
        S = (safe_h_full / kept_h) * roi.zoom;
        float s_min_h = safe_h_full / roi_h;
        if (S < s_min_h) S = s_min_h;
        sx = S;
        sy = S;

        float raw_dst_w = roi_w * S;
        dst_y = top_y;
        dst_h = safe_h_full;
        if (raw_dst_w >= fwin_w) {
            dst_w = fwin_w;
            dst_x = 0.0f;
        } else {
            dst_w = raw_dst_w;
            dst_x = (fwin_w - dst_w) * 0.5f;
        }
        if (dst_w < fwin_w - 2.0f && cfg->feather_px > 0.5f) {
            feather_uv = iccoa_clampf(cfg->feather_px / dst_w, 0.0f, 0.25f);
        } else {
            feather_uv = 0.0f;
        }
        radius_px = 0.0f;
    }

    if (eff_mode == ICCOA_MODE_ASPECT_FILL || eff_mode == ICCOA_MODE_CENTER_FEATHER) {
        sample_w = dst_w / sx;
        sample_h = dst_h / sy;
        if (sample_w > roi_w) sample_w = roi_w;
        if (sample_h > roi_h) sample_h = roi_h;

        float u_max = roi_x0 + roi_w - sample_w;
        float v_max = roi_y0 + roi_h - sample_h;
        if (u_max < roi_x0) u_max = roi_x0;
        if (v_max < roi_y0) v_max = roi_y0;

        float local_anchor_y = iccoa_clampf((cfg->dst_anchor_y * fwin_h - top_y) / safe_h_full, 0.15f, 0.90f);
        u_px = iccoa_clampf(car_src_x - cfg->dst_anchor_x * sample_w, roi_x0, u_max);
        v_px = iccoa_clampf(car_src_y - local_anchor_y * sample_h, roi_y0, v_max);
    }

    out->u0 = u_px / fsrc_w;
    out->v0 = v_px / fsrc_h;
    out->du = sample_w / fsrc_w;
    out->dv = sample_h / fsrc_h;

    out->dst_x = dst_x;
    out->dst_y = dst_y;
    out->dst_w = dst_w;
    out->dst_h = dst_h;

    out->feather[0] = 0.0f;
    out->feather[1] = 1.0f;
    out->feather[2] = feather_uv;
    out->feather[3] = 0.0f;

    out->radius_px = radius_px;
    out->scale_x   = sx;
    out->scale_y   = sy;

    out->eff_mode  = eff_mode;
    out->eff_split = use_split;
    out->eff_brand = bid;
    out->scale     = S;
    out->roi_ar    = roi_ar;
    out->sample_w  = sample_w;
    out->sample_h  = sample_h;
    out->car_dst_x = dst_x + (car_src_x - u_px) * sx;
    out->car_dst_y = dst_y + (car_src_y - v_px) * sy;
}

void iccoa_dual_state_compute(const iccoa_crop_config_t *cfg,
                              int src_w, int src_h,
                              int win_w, int win_h,
                              int brand_id, int detected_split,
                              float dual_t,
                              iccoa_dual_state_result_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    iccoa_crop_config_t def_cfg;
    if (!cfg) {
        iccoa_crop_config_init(&def_cfg);
        cfg = &def_cfg;
    }

    float tc = iccoa_clampf(dual_t, 0.0f, 1.0f);
    float e  = tc * tc * (3.0f - 2.0f * tc); /* smoothstep 缓动曲线 */

    iccoa_crop_result_t app_res;
    iccoa_crop_compute(cfg, src_w, src_h, win_w, win_h, brand_id, detected_split, &app_res);

    int bid = app_res.eff_brand;
    iccoa_roi_t desk_roi = cfg->profiles[bid].full;
    float left_ratio = iccoa_resolve_left_crop(cfg, &desk_roi, bid, src_w > 0 ? src_w : 1664);
    desk_roi.left   = left_ratio;
    desk_roi.top    = 0.0f;
    desk_roi.bottom = 0.0f;
    desk_roi.right  = 0.0f;
    iccoa_sanitize_roi(&desk_roi);

    out->dock_crop_ratio = desk_roi.left;
    out->ease = e;

    float fsrc_w = (float)(src_w > 0 ? src_w : 1664);
    float fsrc_h = (float)(src_h > 0 ? src_h : 736);
    float fwin_w = (float)(win_w > 0 ? win_w : 1920);
    float fwin_h = (float)(win_h > 0 ? win_h : 639);

    float top_y   = iccoa_clampf((float)cfg->safe_top_px, 0.0f, fwin_h * 0.40f);
    float bot_pad = iccoa_clampf((float)cfg->safe_bottom_px, 0.0f, fwin_h * 0.30f);
    float safe_h  = fwin_h - top_y - bot_pad;
    if (safe_h < 64.0f) safe_h = fwin_h - top_y;
    if (safe_h < 64.0f) safe_h = fwin_h;

    out->bg_x = 0.0f;
    out->bg_y = top_y;
    out->bg_w = fwin_w;
    out->bg_h = safe_h;

    float bg_zoom = iccoa_clampf(cfg->desktop_bg_zoom, 1.00f, 1.40f);
    out->bg_du = 1.0f / bg_zoom;
    out->bg_dv = 1.0f / bg_zoom;
    out->bg_u0 = (1.0f - out->bg_du) * 0.5f;
    out->bg_v0 = (1.0f - out->bg_dv) * 0.5f;
    out->bg_alpha  = e;
    out->bg_darken = iccoa_clampf(cfg->desktop_bg_darken, 0.0f, 0.85f);

    /* 原车双表盘居中模式：左右区域永久留给原车数字表盘，绝不画全宽毛玻璃背景 */
    if (app_res.eff_mode == ICCOA_MODE_OEM_DIAL) {
        out->fg = app_res;
        out->draw_bg = 0;
        out->use_alpha_feather = 0;
        return;
    }

    /* 稳态 App（e < 0.005）：完全跳过模糊背景与 Alpha 羽化，0 额外开销 */
    if (e < 0.005f || src_w <= 0 || src_h <= 0 || win_w <= 0 || win_h <= 0) {
        out->fg = app_res;
        out->draw_bg = 0;
        out->use_alpha_feather = 0;
        return;
    }

    /* 桌面态（t=1）：去 Dock 内容按 1:1 严格等比居中（0.00% 畸变，图标不拉扁） */
    float desk_roi_w = (1.0f - desk_roi.left) * fsrc_w;
    float desk_roi_h = fsrc_h;
    if (desk_roi_w < 16.0f) desk_roi_w = 16.0f;
    if (desk_roi_h < 16.0f) desk_roi_h = 16.0f;

    float s_fit = safe_h / desk_roi_h;
    float s_w   = fwin_w / desk_roi_w;
    if (s_w < s_fit) s_fit = s_w;

    float desk_dst_w = desk_roi_w * s_fit;
    float desk_dst_h = desk_roi_h * s_fit;
    float desk_dst_x = (fwin_w - desk_dst_w) * 0.5f;
    float desk_dst_y = top_y + (safe_h - desk_dst_h) * 0.5f;

    float desk_u0 = desk_roi.left;
    float desk_v0 = 0.0f;
    float desk_du = 1.0f - desk_roi.left;
    float desk_dv = 1.0f;

    out->fg = app_res;
    out->fg.dst_x = app_res.dst_x + (desk_dst_x - app_res.dst_x) * e;
    out->fg.dst_y = app_res.dst_y + (desk_dst_y - app_res.dst_y) * e;
    out->fg.dst_w = app_res.dst_w + (desk_dst_w - app_res.dst_w) * e;
    out->fg.dst_h = app_res.dst_h + (desk_dst_h - app_res.dst_h) * e;
    out->fg.u0    = app_res.u0    + (desk_u0    - app_res.u0)    * e;
    out->fg.v0    = app_res.v0    + (desk_v0    - app_res.v0)    * e;
    out->fg.du    = app_res.du    + (desk_du    - app_res.du)    * e;
    out->fg.dv    = app_res.dv    + (desk_dv    - app_res.dv)    * e;
    out->fg.sample_w = out->fg.du * fsrc_w;
    out->fg.sample_h = out->fg.dv * fsrc_h;
    out->fg.scale_x  = (out->fg.sample_w > 1.0f) ? (out->fg.dst_w / out->fg.sample_w) : 1.0f;
    out->fg.scale_y  = (out->fg.sample_h > 1.0f) ? (out->fg.dst_h / out->fg.sample_h) : 1.0f;
    out->fg.scale    = out->fg.scale_y;
    out->fg.radius_px = app_res.radius_px * (1.0f - e);

    int has_side_margin = (out->fg.dst_w < fwin_w - 2.0f) ? 1 : 0;
    out->draw_bg = (cfg->desktop_bg_style == ICCOA_BG_BLUR_FILL && has_side_margin) ? 1 : 0;

    if (has_side_margin && cfg->desktop_feather_px > 0.5f) {
        float fpx = iccoa_clampf(cfg->desktop_feather_px, 0.0f, 200.0f) * e;
        float fuv = iccoa_clampf(fpx / out->fg.dst_w, 0.0f, 0.20f);
        out->fg.feather[0] = 1.0f; /* u_feather.x > 0.5 -> Alpha 羽化，无黑边压暗 */
        out->fg.feather[1] = 1.0f;
        out->fg.feather[2] = fuv;
        out->fg.feather[3] = 0.0f;
        out->use_alpha_feather = 1;
    } else {
        out->fg.feather[0] = 0.0f;
        out->fg.feather[1] = 1.0f;
        out->fg.feather[2] = app_res.feather[2] * (1.0f - e);
        out->fg.feather[3] = 0.0f;
        out->use_alpha_feather = 0;
    }
}

void iccoa_crop_to_blit_rects(const iccoa_crop_result_t *res,
                              int src_w, int src_h,
                              int win_w, int win_h,
                              iccoa_blit_rects_t *out) {
    if (!res || !out || src_w <= 0 || src_h <= 0 || win_w <= 0 || win_h <= 0) return;

    int sx = (int)(res->u0 * (float)src_w + 0.5f);
    int sy = (int)(res->v0 * (float)src_h + 0.5f);
    int sw = (int)(res->du * (float)src_w + 0.5f);
    int sh = (int)(res->dv * (float)src_h + 0.5f);

    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    sx &= ~1;
    sy &= ~1;
    if (sx + sw > src_w) sw = src_w - sx;
    if (sy + sh > src_h) sh = src_h - sy;
    sw &= ~1;
    sh &= ~1;
    if (sw < 2) sw = (src_w >= 2) ? 2 : 1;
    if (sh < 2) sh = (src_h >= 2) ? 2 : 1;

    int dx = (int)(res->dst_x + 0.5f);
    int dy = (int)(res->dst_y + 0.5f);
    int dw = (int)(res->dst_w + 0.5f);
    int dh = (int)(res->dst_h + 0.5f);
    if (dx < 0) dx = 0;
    if (dy < 0) dy = 0;
    if (dx + dw > win_w) dw = win_w - dx;
    if (dy + dh > win_h) dh = win_h - dy;
    if (dw < 2) dw = (win_w >= 2) ? 2 : 1;
    if (dh < 2) dh = (win_h >= 2) ? 2 : 1;

    out->sx = sx;
    out->sy = sy;
    out->sw = sw;
    out->sh = sh;
    out->dx = dx;
    out->dy = dy;
    out->dw = dw;
    out->dh = dh;
    out->need_clear_black = (dx > 0 || dy > 0 || dw < win_w || dh < win_h) ? 1 : 0;
}

/* ---- 160x64 统一像素视图（支持 RGB565 与 QNX BGRX8888） ---- */

typedef struct {
    int            is_rgb565;
    const uint16_t *p565;
    const uint8_t  *pbgrx;
    int            stride; /* RGB565: 像素步幅；BGRX8888: 字节步幅 */
} iccoa_probe_view_t;

static inline void iccoa_probe_get_rgb(const iccoa_probe_view_t *v, int x, int y,
                                       int *r, int *g, int *b) {
    if (v->is_rgb565) {
        uint16_t px = v->p565[(size_t)y * (size_t)v->stride + (size_t)x];
        int r5 = (int)((px >> 11) & 31u);
        int g6 = (int)((px >> 5)  & 63u);
        int b5 = (int)(px & 31u);
        *r = (r5 << 3) | (r5 >> 2);
        *g = (g6 << 2) | (g6 >> 4);
        *b = (b5 << 3) | (b5 >> 2);
    } else {
        /* QNX Tegra SCREEN_FORMAT_RGBX8888 小端内存序为 [B, G, R, X] */
        const uint8_t *p = v->pbgrx + (size_t)y * (size_t)v->stride + (size_t)x * 4u;
        *b = (int)p[0];
        *g = (int)p[1];
        *r = (int)p[2];
    }
}

/* ---- 160x64 自动分屏/全屏探测器（含 20 帧滞回防抖） ---- */

void iccoa_split_detector_init(iccoa_split_detector_t *det) {
    if (!det) return;
    memset(det, 0, sizeof(*det));
}

static int iccoa_split_detect_core(iccoa_split_detector_t *det,
                                   const iccoa_crop_config_t *cfg,
                                   const iccoa_probe_view_t *view,
                                   int w, int h, int brand_id) {
    if (!det) return 0;
    det->frames++;

    if (!view || w < 64 || h < 32 || brand_id == ICCOA_BRAND_FULLSCREEN) {
        det->last_vote = 0;
        if (det->is_split != 0) {
            if (++det->streak >= ICCOA_SPLIT_HYST_FRAMES) {
                det->is_split = 0;
                det->streak = 0;
            }
        } else {
            det->streak = 0;
        }
        return det->is_split;
    }

    int bid = (brand_id >= 0 && brand_id < ICCOA_BRAND_COUNT) ? brand_id : ICCOA_BRAND_GENERIC;
    float split_right = cfg ? cfg->profiles[bid].split.right : k_default_profiles[bid].split.right;
    if (split_right < 0.12f || split_right > 0.45f) split_right = 0.27f;

    float u_seam = 1.0f - split_right + 0.008f;
    int x_min = (int)((u_seam - 0.038f) * (float)w);
    int x_max = (int)((u_seam + 0.038f) * (float)w);
    if (x_min < 20) x_min = 20;
    if (x_max > w - 8) x_max = w - 8;

    int y0 = (h * 10) / 100;
    int y1 = (h * 90) / 100;
    if (y0 < 4) y0 = 4;
    if (y1 > h - 4) y1 = h - 4;
    int nrows = y1 - y0;

    int bx0 = (w * 18) / 100;
    int bx1 = x_min - 4;
    if (bx1 <= bx0 + 8) { bx0 = 16; bx1 = x_min - 2; }

    int tr = 0, tg = 0, tb = 0, br = 0, bg = 0, bb = 0, bcnt = 0;
    for (int x = bx0; x < bx1; x++) {
        int r, g, b;
        iccoa_probe_get_rgb(view, x, 0, &r, &g, &b);     tr += r; tg += g; tb += b;
        iccoa_probe_get_rgb(view, x, 1, &r, &g, &b);     tr += r; tg += g; tb += b;
        iccoa_probe_get_rgb(view, x, h - 2, &r, &g, &b); br += r; bg += g; bb += b;
        iccoa_probe_get_rgb(view, x, h - 1, &r, &g, &b); br += r; bg += g; bb += b;
        bcnt += 2;
    }
    float top_r = (float)tr / (float)bcnt;
    float top_g = (float)tg / (float)bcnt;
    float top_b = (float)tb / (float)bcnt;
    float bot_r = (float)br / (float)bcnt;
    float bot_g = (float)bg / (float)bcnt;
    float bot_b = (float)bb / (float)bcnt;
    float bg_r = 0.5f * (top_r + bot_r);
    float bg_g = 0.5f * (top_g + bot_g);
    float bg_b = 0.5f * (top_b + bot_b);
    float tb_diff = (iccoa_fabsf(top_r - bot_r) + iccoa_fabsf(top_g - bot_g) + iccoa_fabsf(top_b - bot_b)) / 3.0f;

    int vote = 0;
    int best_x = -1;
    float best_score = -1.0f;
    float best_vgrad = 999.0f;
    float best_bg_dist = 999.0f;
    float best_lr_min = 0.0f;

    for (int x = x_min; x <= x_max; x++) {
        int sr = 0, sg = 0, sb = 0;
        int prev_r = 0, prev_g = 0, prev_b = 0;
        int vgrad_sum = 0;
        int ldiff_sum = 0, rdiff_sum = 0;

        for (int y = y0; y < y1; y++) {
            int r, g, b, lr, lg, lb, rr, rg, rb;
            iccoa_probe_get_rgb(view, x, y, &r, &g, &b);
            sr += r; sg += g; sb += b;
            if (y > y0) {
                vgrad_sum += iccoa_iabs(r - prev_r) + iccoa_iabs(g - prev_g) + iccoa_iabs(b - prev_b);
            }
            prev_r = r; prev_g = g; prev_b = b;

            iccoa_probe_get_rgb(view, x - 3, y, &lr, &lg, &lb);
            iccoa_probe_get_rgb(view, x + 3, y, &rr, &rg, &rb);
            ldiff_sum += iccoa_iabs(r - lr) + iccoa_iabs(g - lg) + iccoa_iabs(b - lb);
            rdiff_sum += iccoa_iabs(r - rr) + iccoa_iabs(g - rg) + iccoa_iabs(b - rb);
        }

        float mr = (float)sr / (float)nrows;
        float mg = (float)sg / (float)nrows;
        float mb = (float)sb / (float)nrows;

        float vdev_sum = 0.0f;
        for (int y = y0; y < y1; y++) {
            int r, g, b;
            iccoa_probe_get_rgb(view, x, y, &r, &g, &b);
            vdev_sum += iccoa_fabsf((float)r - mr) + iccoa_fabsf((float)g - mg) + iccoa_fabsf((float)b - mb);
        }

        float vdev  = vdev_sum / (float)(nrows * 3);
        float vgrad = (float)vgrad_sum / (float)((nrows - 1) * 3);
        float ldiff = (float)ldiff_sum / (float)(nrows * 3);
        float rdiff = (float)rdiff_sum / (float)(nrows * 3);
        float lr_min = (ldiff < rdiff) ? ldiff : rdiff;

        float d_mid = (iccoa_fabsf(mr - bg_r)  + iccoa_fabsf(mg - bg_g)  + iccoa_fabsf(mb - bg_b))  / 3.0f;
        float d_top = (iccoa_fabsf(mr - top_r) + iccoa_fabsf(mg - top_g) + iccoa_fabsf(mb - top_b)) / 3.0f;
        float d_bot = (iccoa_fabsf(mr - bot_r) + iccoa_fabsf(mg - bot_g) + iccoa_fabsf(mb - bot_b)) / 3.0f;
        float bg_dist = d_mid;
        if (d_top < bg_dist) bg_dist = d_top;
        if (d_bot < bg_dist) bg_dist = d_bot;

        int rx0 = x + 4;
        int rx1 = w - 4;
        float rbg_dist = 0.0f;
        if (rx1 > rx0 + 4) {
            int rtr = 0, rtg = 0, rtb = 0, rcnt = 0;
            for (int rx = rx0; rx < rx1; rx++) {
                int r, g, b;
                iccoa_probe_get_rgb(view, rx, 0, &r, &g, &b);     rtr += r; rtg += g; rtb += b;
                iccoa_probe_get_rgb(view, rx, h - 1, &r, &g, &b); rtr += r; rtg += g; rtb += b;
                rcnt += 2;
            }
            float rmr = (float)rtr / (float)rcnt;
            float rmg = (float)rtg / (float)rcnt;
            float rmb = (float)rtb / (float)rcnt;
            rbg_dist = (iccoa_fabsf(mr - rmr) + iccoa_fabsf(mg - rmg) + iccoa_fabsf(mb - rmb)) / 3.0f;
        }

        int is_seam_col = (vgrad <= 2.4f &&
                           vdev <= 11.5f &&
                           bg_dist <= 11.0f &&
                           tb_diff <= 22.0f &&
                           rbg_dist <= 16.0f &&
                           ldiff >= 9.0f &&
                           rdiff >= 9.0f &&
                           lr_min >= (vgrad * 3.0f + 6.0f));
        float score = lr_min / (vgrad + 0.5f) - bg_dist * 0.5f;
        if (is_seam_col) {
            vote = 1;
            if (score > best_score) {
                best_score = score;
                best_x = x;
                best_vgrad = vgrad;
                best_bg_dist = bg_dist;
                best_lr_min = lr_min;
            }
        } else if (best_x < 0 && vgrad < best_vgrad) {
            best_vgrad = vgrad;
            best_bg_dist = bg_dist;
            best_lr_min = lr_min;
        }
    }

    det->last_vote    = vote;
    det->last_seam_x  = best_x;
    det->last_vgrad   = best_vgrad;
    det->last_bg_dist = best_bg_dist;
    det->last_lr_min  = best_lr_min;

    if (vote != det->is_split) {
        det->streak++;
        if (det->streak >= ICCOA_SPLIT_HYST_FRAMES) {
            det->is_split = vote;
            det->streak = 0;
        }
    } else {
        det->streak = 0;
    }

    return det->is_split;
}

int iccoa_split_detect_rgb565(iccoa_split_detector_t *det,
                              const iccoa_crop_config_t *cfg,
                              const uint16_t *rgb565, int w, int h, int stride_px,
                              int brand_id) {
    if (!rgb565 || stride_px < w) return det ? det->is_split : 0;
    iccoa_probe_view_t view;
    view.is_rgb565 = 1;
    view.p565 = rgb565;
    view.pbgrx = NULL;
    view.stride = stride_px;
    return iccoa_split_detect_core(det, cfg, &view, w, h, brand_id);
}

int iccoa_split_detect_bgrx8888(iccoa_split_detector_t *det,
                                const iccoa_crop_config_t *cfg,
                                const uint8_t *bgrx, int w, int h, int stride_bytes,
                                int brand_id) {
    if (!bgrx || stride_bytes < w * 4) return det ? det->is_split : 0;
    iccoa_probe_view_t view;
    view.is_rgb565 = 0;
    view.p565 = NULL;
    view.pbgrx = bgrx;
    view.stride = stride_bytes;
    return iccoa_split_detect_core(det, cfg, &view, w, h, brand_id);
}

/* ---- 超轻量 160x64 桌面/软件双态探测器 (<0.12ms，10Hz 抽样，0.4s 展开 / 0.8s 收回，0.5s 运动抑制) ---- */

void iccoa_desktop_detector_init(iccoa_desktop_detector_t *det) {
    if (!det) return;
    memset(det, 0, sizeof(*det));
    iccoa_split_detector_init(&det->card_det);
}

static int iccoa_desktop_detect_core(iccoa_desktop_detector_t *det,
                                     const iccoa_crop_config_t *cfg,
                                     const iccoa_probe_view_t *view,
                                     int w, int h,
                                     int src_w, int brand_id,
                                     uint64_t now_ms, int app_prior_hint) {
    if (!det) return 0;
    if (!view || w < 64 || h < 32) return det->is_desktop;

    /* 10Hz 节流抽样（~100ms 一次，0.4s=4次展开 / 0.8s=8次收回） */
    if (det->samples > 0u && now_ms >= det->last_sample_ms &&
        (now_ms - det->last_sample_ms) < (uint64_t)ICCOA_DESKTOP_SAMPLE_MS) {
        return det->is_desktop;
    }
    det->last_sample_ms = now_ms;
    det->samples++;

    iccoa_crop_config_t def_cfg;
    if (!cfg) {
        iccoa_crop_config_init(&def_cfg);
        cfg = &def_cfg;
    }

    int bid = iccoa_resolve_effective_brand(cfg, brand_id);
    float left_ratio = iccoa_resolve_left_crop(cfg, &cfg->profiles[bid].full, bid,
                                               (src_w > 0) ? src_w : 1664);

    int x0 = (int)(left_ratio * (float)w + 0.5f);
    x0 = iccoa_clampi(x0, 0, w / 3);
    int ax0 = x0 + 2;
    int ax1 = w - 2;
    int ay0 = 2;
    int ay1 = h - 2;
    if (ax1 - ax0 < 32 || ay1 - ay0 < 20) {
        det->last_raw_vote = 0;
        return det->is_desktop;
    }

    /* 1. 0.5s 帧间运动 MAD 检测（40x16 = 640 像素，动态地图/视频 MAD > 5.0 立即抑制桌面态） */
    uint8_t cur_luma[ICCOA_MOTION_W * ICCOA_MOTION_H];
    int aw = ax1 - ax0;
    int ah = ay1 - ay0;
    for (int my = 0; my < ICCOA_MOTION_H; my++) {
        int py = ay0 + (my * ah + (ah >> 1)) / ICCOA_MOTION_H;
        if (py >= ay1) py = ay1 - 1;
        for (int mx = 0; mx < ICCOA_MOTION_W; mx++) {
            int px = ax0 + (mx * aw + (aw >> 1)) / ICCOA_MOTION_W;
            if (px >= ax1) px = ax1 - 1;
            int r, g, b;
            iccoa_probe_get_rgb(view, px, py, &r, &g, &b);
            cur_luma[my * ICCOA_MOTION_W + mx] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
        }
    }

    int ref_idx = -1;
    int other = 1 - det->snap_cur;
    if (det->snap_valid[other] && now_ms >= det->snap_ms[other] &&
        (now_ms - det->snap_ms[other]) >= 250ULL) {
        ref_idx = other;
    } else if (det->snap_valid[det->snap_cur] && now_ms >= det->snap_ms[det->snap_cur] &&
               (now_ms - det->snap_ms[det->snap_cur]) >= 150ULL) {
        ref_idx = det->snap_cur;
    }

    float motion_mad = 0.0f;
    if (ref_idx >= 0) {
        uint32_t mad_sum = 0u;
        const uint8_t *ref = det->snap[ref_idx];
        for (int i = 0; i < ICCOA_MOTION_W * ICCOA_MOTION_H; i++) {
            mad_sum += (uint32_t)iccoa_iabs((int)cur_luma[i] - (int)ref[i]);
        }
        motion_mad = (float)mad_sum / (float)(ICCOA_MOTION_W * ICCOA_MOTION_H);
    }

    if (!det->snap_valid[det->snap_cur]) {
        memcpy(det->snap[det->snap_cur], cur_luma, sizeof(cur_luma));
        det->snap_ms[det->snap_cur] = now_ms;
        det->snap_valid[det->snap_cur] = 1;
    } else if (now_ms >= det->snap_ms[det->snap_cur] + 450ULL) {
        det->snap_cur = 1 - det->snap_cur;
        memcpy(det->snap[det->snap_cur], cur_luma, sizeof(cur_luma));
        det->snap_ms[det->snap_cur] = now_ms;
        det->snap_valid[det->snap_cur] = 1;
    }

    int motion_sup = (motion_mad > ICCOA_DESKTOP_MOTION_TH) ? 1 : 0;
    det->last_motion_mad = motion_mad;
    det->last_motion_sup = motion_sup;

    /* 2. 去 Dock 步长 2 采样网格（~71x30 = ~2130 像素）：壁纸外围连续性 + 水平走廊 + >=3 孤立图标列团块 */
    enum { MAX_GX = 80, MAX_GY = 32 };
    int nw = (aw + 1) / 2;
    int nh = (ah + 1) / 2;
    if (nw > MAX_GX) nw = MAX_GX;
    if (nh > MAX_GY) nh = MAX_GY;

    uint8_t top_rgb[MAX_GX][3];
    uint8_t bot_rgb[MAX_GX][3];
    uint8_t left_rgb[MAX_GY][3];
    uint8_t right_rgb[MAX_GY][3];

    int y_top = ay0;
    int y_bot = ay0 + (nh - 1) * 2;
    if (y_bot >= ay1) y_bot = ay1 - 1;
    int x_left = ax0;
    int x_right = ax0 + (nw - 1) * 2;
    if (x_right >= ax1) x_right = ax1 - 1;

    int smooth_pairs = 0, total_pairs = 0, grad_sum = 0;
    int perim_luma_sum = 0, perim_luma_cnt = 0;
    for (int ix = 0; ix < nw; ix++) {
        int px = ax0 + ix * 2;
        if (px >= ax1) px = ax1 - 1;
        int r, g, b;
        iccoa_probe_get_rgb(view, px, y_top, &r, &g, &b);
        top_rgb[ix][0] = (uint8_t)r; top_rgb[ix][1] = (uint8_t)g; top_rgb[ix][2] = (uint8_t)b;
        perim_luma_sum += (r * 77 + g * 150 + b * 29) >> 8;
        iccoa_probe_get_rgb(view, px, y_bot, &r, &g, &b);
        bot_rgb[ix][0] = (uint8_t)r; bot_rgb[ix][1] = (uint8_t)g; bot_rgb[ix][2] = (uint8_t)b;
        perim_luma_sum += (r * 77 + g * 150 + b * 29) >> 8;
        perim_luma_cnt += 2;
        if (ix > 0) {
            int dt = iccoa_iabs((int)top_rgb[ix][0] - (int)top_rgb[ix - 1][0]) +
                     iccoa_iabs((int)top_rgb[ix][1] - (int)top_rgb[ix - 1][1]) +
                     iccoa_iabs((int)top_rgb[ix][2] - (int)top_rgb[ix - 1][2]);
            int db = iccoa_iabs((int)bot_rgb[ix][0] - (int)bot_rgb[ix - 1][0]) +
                     iccoa_iabs((int)bot_rgb[ix][1] - (int)bot_rgb[ix - 1][1]) +
                     iccoa_iabs((int)bot_rgb[ix][2] - (int)bot_rgb[ix - 1][2]);
            if (dt <= 27) smooth_pairs++;
            if (db <= 27) smooth_pairs++;
            grad_sum += dt + db;
            total_pairs += 2;
        }
    }
    for (int iy = 0; iy < nh; iy++) {
        int py = ay0 + iy * 2;
        if (py >= ay1) py = ay1 - 1;
        int r, g, b;
        iccoa_probe_get_rgb(view, x_left, py, &r, &g, &b);
        left_rgb[iy][0] = (uint8_t)r; left_rgb[iy][1] = (uint8_t)g; left_rgb[iy][2] = (uint8_t)b;
        iccoa_probe_get_rgb(view, x_right, py, &r, &g, &b);
        right_rgb[iy][0] = (uint8_t)r; right_rgb[iy][1] = (uint8_t)g; right_rgb[iy][2] = (uint8_t)b;
        if (iy > 0) {
            int dl = iccoa_iabs((int)left_rgb[iy][0] - (int)left_rgb[iy - 1][0]) +
                     iccoa_iabs((int)left_rgb[iy][1] - (int)left_rgb[iy - 1][1]) +
                     iccoa_iabs((int)left_rgb[iy][2] - (int)left_rgb[iy - 1][2]);
            int dr = iccoa_iabs((int)right_rgb[iy][0] - (int)right_rgb[iy - 1][0]) +
                     iccoa_iabs((int)right_rgb[iy][1] - (int)right_rgb[iy - 1][1]) +
                     iccoa_iabs((int)right_rgb[iy][2] - (int)right_rgb[iy - 1][2]);
            if (dl <= 27) smooth_pairs++;
            if (dr <= 27) smooth_pairs++;
            grad_sum += dl + dr;
            total_pairs += 2;
        }
    }

    float perim_smooth = (total_pairs > 0) ? ((float)smooth_pairs / (float)total_pairs) : 0.0f;
    float perim_grad   = (total_pairs > 0) ? ((float)grad_sum / (float)(total_pairs * 3)) : 99.0f;
    int perim_luma     = (perim_luma_cnt > 0) ? (perim_luma_sum / perim_luma_cnt) : 128;

    /* 前景掩码 fg[iy][ix]：对水平/垂直插值壁纸取 min 色差，暗色主题自动下调阈值防止夜间地图路网混入壁纸 */
    uint8_t fg[MAX_GY][MAX_GX];
    int base_th = (perim_luma < 75) ? 20 : 30;
    int fg_th = base_th + (int)(perim_grad * 1.5f);
    fg_th = iccoa_clampi(fg_th, 18, 60);

    int inner_nx = nw - 2;
    int inner_ny = nh - 2;
    int fg_total = 0;
    int fg_dist_sum = 0;
    int bg_total = 0;
    int bg_rough = 0;
    int row_fg_cnt[MAX_GY];
    memset(row_fg_cnt, 0, sizeof(row_fg_cnt));

    int denom_x = (nw > 1) ? (nw - 1) : 1;
    int denom_y = (nh > 1) ? (nh - 1) : 1;
    int bg_grad_th = (perim_luma < 75) ? 10 : 16;

    for (int iy = 1; iy < nh - 1; iy++) {
        int py = ay0 + iy * 2;
        if (py >= ay1) py = ay1 - 1;
        int wy1 = (iy * 256) / denom_y;
        int wy0 = 256 - wy1;
        int lr = left_rgb[iy][0],  lg = left_rgb[iy][1],  lb = left_rgb[iy][2];
        int rr = right_rgb[iy][0], rg = right_rgb[iy][1], rb = right_rgb[iy][2];
        int rcnt = 0;
        int prev_r = lr, prev_g = lg, prev_b = lb;
        int prev_is_fg = 0;
        for (int ix = 1; ix < nw - 1; ix++) {
            int px = ax0 + ix * 2;
            if (px >= ax1) px = ax1 - 1;
            int r, g, b;
            iccoa_probe_get_rgb(view, px, py, &r, &g, &b);

            int wx1 = (ix * 256) / denom_x;
            int wx0 = 256 - wx1;
            int hr = (lr * wx0 + rr * wx1) >> 8;
            int hg = (lg * wx0 + rg * wx1) >> 8;
            int hb = (lb * wx0 + rb * wx1) >> 8;
            int dh = iccoa_iabs(r - hr) + iccoa_iabs(g - hg) + iccoa_iabs(b - hb);

            int vr = ((int)top_rgb[ix][0] * wy0 + (int)bot_rgb[ix][0] * wy1) >> 8;
            int vg = ((int)top_rgb[ix][1] * wy0 + (int)bot_rgb[ix][1] * wy1) >> 8;
            int vb = ((int)top_rgb[ix][2] * wy0 + (int)bot_rgb[ix][2] * wy1) >> 8;
            int dv = iccoa_iabs(r - vr) + iccoa_iabs(g - vg) + iccoa_iabs(b - vb);

            int d = (dh < dv) ? dh : dv;
            uint8_t is_fg = (d >= fg_th) ? 1u : 0u;
            fg[iy][ix] = is_fg;
            if (is_fg) {
                rcnt++;
                fg_dist_sum += d;
            } else {
                bg_total++;
                if (ix > 1 && !prev_is_fg) {
                    int nb = iccoa_iabs(r - prev_r) + iccoa_iabs(g - prev_g) + iccoa_iabs(b - prev_b);
                    if (nb >= bg_grad_th) bg_rough++;
                }
            }
            prev_r = r; prev_g = g; prev_b = b;
            prev_is_fg = (int)is_fg;
        }
        row_fg_cnt[iy] = rcnt;
        fg_total += rcnt;
    }

    int inner_total = inner_nx * inner_ny;
    float bg_ratio = (inner_total > 0) ? (1.0f - (float)fg_total / (float)inner_total) : 0.0f;
    float bg_rough_ratio = (bg_total > 0) ? ((float)bg_rough / (float)bg_total) : 1.0f;
    int mean_fg_dist = (fg_total > 0) ? (fg_dist_sum / fg_total) : 0;

    /* 水平投影：统计全宽壁纸走廊（行前景 < 12%）与图标带高度 */
    int corridors = 0;
    int icon_bands = 0;
    int max_band_rows = 0;
    int total_band_rows = 0;
    int cur_state = -1; /* 0=corridor, 1=band */
    int cur_len = 0;
    uint8_t row_is_band[MAX_GY];
    memset(row_is_band, 0, sizeof(row_is_band));

    for (int iy = 1; iy < nh - 1; iy++) {
        int is_corr = (row_fg_cnt[iy] * 100 < inner_nx * 12) ? 1 : 0;
        int st = is_corr ? 0 : 1;
        row_is_band[iy] = (uint8_t)st;
        if (st == 1) total_band_rows++;
        if (st != cur_state) {
            if (cur_state == 0 && cur_len >= 1) corridors++;
            else if (cur_state == 1 && cur_len >= 2) {
                icon_bands++;
                if (cur_len > max_band_rows) max_band_rows = cur_len;
            }
            cur_state = st;
            cur_len = 1;
        } else {
            cur_len++;
        }
    }
    if (cur_state == 0 && cur_len >= 1) corridors++;
    else if (cur_state == 1 && cur_len >= 2) {
        icon_bands++;
        if (cur_len > max_band_rows) max_band_rows = cur_len;
    }

    /* 垂直投影（仅在图标带行上聚合）：统计 >=3 个等距、宽度一致的孤立图标列团块 */
    int blobs = 0;
    int min_blob_cols = 999;
    int max_blob_cols = 0;
    int blob_centers[16];
    int gap_cols = 0;
    if (total_band_rows > 0) {
        int in_blob = 0;
        int blob_start = 0;
        int blob_len = 0;
        for (int ix = 1; ix < nw - 1; ix++) {
            int ccnt = 0;
            for (int iy = 1; iy < nh - 1; iy++) {
                if (row_is_band[iy] && fg[iy][ix]) ccnt++;
            }
            int active_col = (ccnt * 100 >= total_band_rows * 22) ? 1 : 0;
            if (!active_col) gap_cols++;
            if (active_col) {
                if (!in_blob) { in_blob = 1; blob_start = ix; blob_len = 1; }
                else blob_len++;
            } else if (in_blob) {
                if (blob_len >= 2) {
                    if (blobs < 16) blob_centers[blobs] = blob_start * 2 + blob_len; /* 2x center */
                    blobs++;
                    if (blob_len < min_blob_cols) min_blob_cols = blob_len;
                    if (blob_len > max_blob_cols) max_blob_cols = blob_len;
                }
                in_blob = 0;
                blob_len = 0;
            }
        }
        if (in_blob && blob_len >= 2) {
            if (blobs < 16) blob_centers[blobs] = blob_start * 2 + blob_len;
            blobs++;
            if (blob_len < min_blob_cols) min_blob_cols = blob_len;
            if (blob_len > max_blob_cols) max_blob_cols = blob_len;
        }
    }

    /* 等距与宽度一致性校验：排除地图零星路牌/按钮误凑 3 团块 */
    int spacing_ok = 0;
    if (blobs >= 3 && blobs <= 8 && min_blob_cols >= 2) {
        int min_step = 9999, max_step = 0;
        for (int k = 1; k < blobs && k < 16; k++) {
            int step = blob_centers[k] - blob_centers[k - 1];
            if (step < min_step) min_step = step;
            if (step > max_step) max_step = step;
        }
        int span = (blobs <= 16) ? ((blob_centers[blobs - 1] - blob_centers[0]) / 2) : 0;
        if (min_step > 0 &&
            max_step * 10 <= min_step * 23 &&
            max_blob_cols <= min_blob_cols * 2 + 2 &&
            span * 100 >= inner_nx * 35) {
            spacing_ok = 1;
        }
    }

    int perim_ok = (perim_smooth >= 0.72f && bg_rough_ratio <= 0.14f);
    int bg_ok    = (bg_ratio >= 0.35f && bg_ratio <= 0.96f && mean_fg_dist >= 48);
    int horiz_ok = (corridors >= 2 && icon_bands >= 1 && icon_bands <= 3 &&
                    max_band_rows * 100 <= inner_ny * 54);
    int vert_ok  = (spacing_ok &&
                    max_blob_cols * 100 <= inner_nx * 26 &&
                    gap_cols * 100 >= inner_nx * 20);

    int icon_vote = (perim_ok && bg_ok && horiz_ok && vert_ok) ? 1 : 0;

    /* 可选卡片式首页竖缝探测（默认 icon_only 关闭，仅 desktop_detect_scope=icon_and_cards 开启） */
    int card_vote = 0;
    if (cfg->desktop_detect_scope == ICCOA_SCOPE_ICON_AND_CARDS) {
        (void)iccoa_split_detect_core(&det->card_det, cfg, view, w, h, bid);
        card_vote = det->card_det.last_vote;
    }

    int raw_vote = (!motion_sup && !app_prior_hint && (icon_vote || card_vote)) ? 1 : 0;

    det->last_perim_smooth = perim_smooth;
    det->last_bg_ratio     = bg_ratio;
    det->last_corridors    = corridors;
    det->last_blobs        = blobs;
    det->last_icon_vote    = icon_vote;
    det->last_card_vote    = card_vote;
    det->last_raw_vote     = raw_vote;

    /* 非对称滞回防抖：桌面->软件 4 次 (~0.4s) 干脆展开；软件->桌面 8 次 (~0.8s) 防抖收回 */
    if (raw_vote != det->is_desktop) {
        det->streak++;
        int need = (raw_vote == 0) ? ICCOA_DESKTOP_EXPAND_HITS : ICCOA_DESKTOP_SHRINK_HITS;
        if (det->streak >= need) {
            det->is_desktop = raw_vote;
            det->streak = 0;
        }
    } else {
        det->streak = 0;
    }

    return det->is_desktop;
}

int iccoa_desktop_detect_rgb565(iccoa_desktop_detector_t *det,
                                const iccoa_crop_config_t *cfg,
                                const uint16_t *rgb565, int w, int h, int stride_px,
                                int src_w, int brand_id,
                                uint64_t now_ms, int app_prior_hint) {
    if (!rgb565 || stride_px < w) return det ? det->is_desktop : 0;
    iccoa_probe_view_t view;
    view.is_rgb565 = 1;
    view.p565 = rgb565;
    view.pbgrx = NULL;
    view.stride = stride_px;
    return iccoa_desktop_detect_core(det, cfg, &view, w, h, src_w, brand_id, now_ms, app_prior_hint);
}

int iccoa_desktop_detect_bgrx8888(iccoa_desktop_detector_t *det,
                                  const iccoa_crop_config_t *cfg,
                                  const uint8_t *bgrx, int w, int h, int stride_bytes,
                                  int src_w, int brand_id,
                                  uint64_t now_ms, int app_prior_hint) {
    if (!bgrx || stride_bytes < w * 4) return det ? det->is_desktop : 0;
    iccoa_probe_view_t view;
    view.is_rgb565 = 0;
    view.p565 = NULL;
    view.pbgrx = bgrx;
    view.stride = stride_bytes;
    return iccoa_desktop_detect_core(det, cfg, &view, w, h, src_w, brand_id, now_ms, app_prior_hint);
}

/* ---- 96x48 光学毛玻璃背景生成器：去 Dock 双线性下采样 + 2 遍定点可分离滑窗盒式模糊 (r=6,4) ---- */

static void iccoa_box_blur_rgb_pass(uint8_t *buf, uint8_t *tmp, int w, int h, int r) {
    int win = r * 2 + 1;
    uint32_t inv = (65536u + (uint32_t)(win / 2)) / (uint32_t)win;

    /* 水平滑窗：buf -> tmp */
    for (int y = 0; y < h; y++) {
        const uint8_t *row = buf + (size_t)y * (size_t)w * 3u;
        uint8_t *trow = tmp + (size_t)y * (size_t)w * 3u;
        int sr = 0, sg = 0, sb = 0;
        for (int k = -r; k <= r; k++) {
            int cx = (k < 0) ? 0 : ((k >= w) ? (w - 1) : k);
            sr += (int)row[cx * 3 + 0];
            sg += (int)row[cx * 3 + 1];
            sb += (int)row[cx * 3 + 2];
        }
        for (int x = 0; x < w; x++) {
            uint32_t rr = ((uint32_t)sr * inv + 32768u) >> 16;
            uint32_t gg = ((uint32_t)sg * inv + 32768u) >> 16;
            uint32_t bb = ((uint32_t)sb * inv + 32768u) >> 16;
            trow[x * 3 + 0] = (uint8_t)(rr > 255u ? 255u : rr);
            trow[x * 3 + 1] = (uint8_t)(gg > 255u ? 255u : gg);
            trow[x * 3 + 2] = (uint8_t)(bb > 255u ? 255u : bb);
            int xl = x - r;     if (xl < 0) xl = 0;
            int xr = x + r + 1; if (xr >= w) xr = w - 1;
            sr += (int)row[xr * 3 + 0] - (int)row[xl * 3 + 0];
            sg += (int)row[xr * 3 + 1] - (int)row[xl * 3 + 1];
            sb += (int)row[xr * 3 + 2] - (int)row[xl * 3 + 2];
        }
    }

    /* 垂直滑窗：tmp -> buf */
    for (int x = 0; x < w; x++) {
        int sr = 0, sg = 0, sb = 0;
        for (int k = -r; k <= r; k++) {
            int cy = (k < 0) ? 0 : ((k >= h) ? (h - 1) : k);
            const uint8_t *p = tmp + ((size_t)cy * (size_t)w + (size_t)x) * 3u;
            sr += (int)p[0]; sg += (int)p[1]; sb += (int)p[2];
        }
        for (int y = 0; y < h; y++) {
            uint8_t *op = buf + ((size_t)y * (size_t)w + (size_t)x) * 3u;
            uint32_t rr = ((uint32_t)sr * inv + 32768u) >> 16;
            uint32_t gg = ((uint32_t)sg * inv + 32768u) >> 16;
            uint32_t bb = ((uint32_t)sb * inv + 32768u) >> 16;
            op[0] = (uint8_t)(rr > 255u ? 255u : rr);
            op[1] = (uint8_t)(gg > 255u ? 255u : gg);
            op[2] = (uint8_t)(bb > 255u ? 255u : bb);
            int yt = y - r;     if (yt < 0) yt = 0;
            int yb = y + r + 1; if (yb >= h) yb = h - 1;
            const uint8_t *pt = tmp + ((size_t)yt * (size_t)w + (size_t)x) * 3u;
            const uint8_t *pb = tmp + ((size_t)yb * (size_t)w + (size_t)x) * 3u;
            sr += (int)pb[0] - (int)pt[0];
            sg += (int)pb[1] - (int)pt[1];
            sb += (int)pb[2] - (int)pt[2];
        }
    }
}

static void iccoa_blur_ambient_core(const iccoa_probe_view_t *view,
                                    int w, int h,
                                    float crop_left_ratio,
                                    uint8_t *out_rgba_96x48) {
    if (!out_rgba_96x48) return;
    if (!view || w < 4 || h < 4) {
        memset(out_rgba_96x48, 0, (size_t)ICCOA_AMBIENT_W * (size_t)ICCOA_AMBIENT_H * 4u);
        return;
    }

    float clr = iccoa_clampf(crop_left_ratio, 0.0f, 0.48f);
    int sx0 = (int)(clr * (float)w + 0.5f);
    sx0 = iccoa_clampi(sx0, 0, w - 2);
    int sw = w - sx0;

    uint8_t buf[ICCOA_AMBIENT_W * ICCOA_AMBIENT_H * 3];
    uint8_t tmp[ICCOA_AMBIENT_W * ICCOA_AMBIENT_H * 3];

    /* 1. 去左 Dock 定点双线性下采样至 96x48 RGB（严格限定 x >= sx0，杜绝 Dock 渗色） */
    int max_x = w - 1;
    int max_y = h - 1;
    for (int dy = 0; dy < ICCOA_AMBIENT_H; dy++) {
        int fy = (((dy * 2 + 1) * h) << 7) / ICCOA_AMBIENT_H - 128;
        if (fy < 0) fy = 0;
        if (fy > (max_y << 8)) fy = max_y << 8;
        int y0 = fy >> 8;
        int y1 = (y0 < max_y) ? (y0 + 1) : max_y;
        int wy1 = fy & 255;
        int wy0 = 256 - wy1;

        for (int dx = 0; dx < ICCOA_AMBIENT_W; dx++) {
            int fx = (((dx * 2 + 1) * sw) << 7) / ICCOA_AMBIENT_W - 128;
            if (fx < 0) fx = 0;
            if (fx > ((sw - 1) << 8)) fx = (sw - 1) << 8;
            int x0 = sx0 + (fx >> 8);
            int x1 = (x0 < max_x) ? (x0 + 1) : max_x;
            int wx1 = fx & 255;
            int wx0 = 256 - wx1;

            int r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            iccoa_probe_get_rgb(view, x0, y0, &r00, &g00, &b00);
            iccoa_probe_get_rgb(view, x1, y0, &r10, &g10, &b10);
            iccoa_probe_get_rgb(view, x0, y1, &r01, &g01, &b01);
            iccoa_probe_get_rgb(view, x1, y1, &r11, &g11, &b11);

            int w00 = wx0 * wy0;
            int w10 = wx1 * wy0;
            int w01 = wx0 * wy1;
            int w11 = wx1 * wy1;

            uint8_t *dp = buf + ((size_t)dy * (size_t)ICCOA_AMBIENT_W + (size_t)dx) * 3u;
            dp[0] = (uint8_t)((r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11 + 32768) >> 16);
            dp[1] = (uint8_t)((g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11 + 32768) >> 16);
            dp[2] = (uint8_t)((b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11 + 32768) >> 16);
        }
    }

    /* 2. 两遍定点可分离滑窗盒式模糊 (r=6, 4)，等价 1920px 全屏 σ≈90px 光学毛玻璃 */
    iccoa_box_blur_rgb_pass(buf, tmp, ICCOA_AMBIENT_W, ICCOA_AMBIENT_H, 6);
    iccoa_box_blur_rgb_pass(buf, tmp, ICCOA_AMBIENT_W, ICCOA_AMBIENT_H, 4);

    /* 3. 打包为紧凑 96x48 RGBA8888 (18KB) 供 GLES2 glTexSubImage2D 直传 */
    for (int i = 0; i < ICCOA_AMBIENT_W * ICCOA_AMBIENT_H; i++) {
        out_rgba_96x48[i * 4 + 0] = buf[i * 3 + 0];
        out_rgba_96x48[i * 4 + 1] = buf[i * 3 + 1];
        out_rgba_96x48[i * 4 + 2] = buf[i * 3 + 2];
        out_rgba_96x48[i * 4 + 3] = 255u;
    }
}

void iccoa_blur_ambient_bgrx8888(const uint8_t *bgrx, int w, int h, int stride_bytes,
                                 float crop_left_ratio,
                                 uint8_t *out_rgba_96x48) {
    if (!bgrx || stride_bytes < w * 4) {
        if (out_rgba_96x48) memset(out_rgba_96x48, 0, (size_t)ICCOA_AMBIENT_W * (size_t)ICCOA_AMBIENT_H * 4u);
        return;
    }
    iccoa_probe_view_t view;
    view.is_rgb565 = 0;
    view.p565 = NULL;
    view.pbgrx = bgrx;
    view.stride = stride_bytes;
    iccoa_blur_ambient_core(&view, w, h, crop_left_ratio, out_rgba_96x48);
}

void iccoa_blur_ambient_rgb565(const uint16_t *rgb565, int w, int h, int stride_px,
                               float crop_left_ratio,
                               uint8_t *out_rgba_96x48) {
    if (!rgb565 || stride_px < w) {
        if (out_rgba_96x48) memset(out_rgba_96x48, 0, (size_t)ICCOA_AMBIENT_W * (size_t)ICCOA_AMBIENT_H * 4u);
        return;
    }
    iccoa_probe_view_t view;
    view.is_rgb565 = 1;
    view.p565 = rgb565;
    view.pbgrx = NULL;
    view.stride = stride_px;
    iccoa_blur_ambient_core(&view, w, h, crop_left_ratio, out_rgba_96x48);
}

int iccoa_wheel_toggle_layout(int is_desktop, int *io_mode) {
    if (!io_mode || !is_desktop) {
        return 0;
    }
    if (*io_mode == ICCOA_MODE_OEM_DIAL) {
        *io_mode = ICCOA_MODE_STRETCH_FILL;
    } else {
        *io_mode = ICCOA_MODE_OEM_DIAL;
    }
    return 1;
}

int iccoa_layout_pref_load(const char *path, int *out_mode) {
    if (!path || !out_mode) return -1;
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char buf[64];
    buf[0] = '\0';
    int rc = -1;
    if (fgets(buf, sizeof(buf), fp)) {
        char *p = buf;
        while (*p && iccoa_is_space(*p)) p++;
        size_t len = strlen(p);
        while (len > 0 && iccoa_is_space(p[len - 1])) p[--len] = '\0';
        if (iccoa_strcasecmp_ascii(p, "oem_dial") == 0 ||
            iccoa_strcasecmp_ascii(p, "oem") == 0) {
            *out_mode = ICCOA_MODE_OEM_DIAL;
            rc = 0;
        } else if (iccoa_strcasecmp_ascii(p, "stretch_fill") == 0 ||
                   iccoa_strcasecmp_ascii(p, "fullscreen") == 0) {
            *out_mode = ICCOA_MODE_STRETCH_FILL;
            rc = 0;
        }
    }
    fclose(fp);
    return rc;
}

int iccoa_layout_pref_save(const char *path, int mode) {
    if (!path || !path[0]) return -1;
    const char *tag = (mode == ICCOA_MODE_STRETCH_FILL) ? "stretch_fill\n" : "oem_dial\n";
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    size_t want = strlen(tag);
    size_t wrote = fwrite(tag, 1, want, fp);
    int cl = fclose(fp);
    return (wrote == want && cl == 0) ? 0 : -1;
}
