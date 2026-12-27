#ifndef ICCOA_VEHICLE_H
#define ICCOA_VEHICLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ICCOA CarLink <-> VW Touareg CR7 (MH2p P2878) Vehicle Fusion & HMI IPC Module
 *
 * Responsibilities:
 *   1. 1Hz poller for VWTouaregPlus http://127.0.0.1:6030/status:
 *        - Extracts effectiveNight, speedKmh, gearMode / gear, reverseGear, oemOverride,
 *          audioFocus (activeConn/activeEntConn power-off & CarPlay detection).
 *        - Maps gear & speed cleanly to ICCOA CONTROL / SENSOR structures.
 *   2. Local UDP 127.0.0.1:50431 listener (100% wire-compatible with touareg-scrcpy & VWICCOABridge):
 *        - 24-byte little-endian packet (magic = 0x56575450 'VWTP'):
 *            1=TAP, 3=RELEASE, 4=PRESS, 5=DRAG, 6=FLICK, 14=RAW2 (dual-finger),
 *            -100=DOCK_HIDE, -101=RELEASE_ALL, -102=POWER_OFF, -103=VIEW_RECT,
 *            -104=POWER_ON, -105=KEY_EVENT (steering wheel & virtual CarLife buttons).
 *        - High-frequency motion coalescing for 50Hz DRAG/FLICK/RAW2 with zero boundary loss.
 *        - Calibrated RAW2 dual-finger geometry expander (dist_scale = 8.08f).
 *   3. /tmp/cluster_cp.state HUD TBT writer for VWClusterNav_v6.jar:
 *        - Translates ICCOA NotifyNavigationInfo (isNavigating, operation, distance,
 *          distanceUnit, where, title1, title2) into exact VWClusterNav key:type:value format.
 *        - Strict CarPlay interlock: detects active wired/wireless CarPlay via bridge state,
 *          :6030 status, and existing cluster_cp.state ownership -> NEVER overwrites active CarPlay!
 *        - QNX RAMFS compliant: no /tmp subdirs, no rename(), single O_WRONLY|O_CREAT|O_TRUNC write().
 */

#define ICCOA_VEHICLE_HTTP_PORT        6030
#define ICCOA_VEHICLE_UDP_PORT         50431
#define ICCOA_VEHICLE_UDP_MAGIC        0x56575450u /* 'VWTP' */
#define ICCOA_VEHICLE_HUD_STATE_PATH      "/tmp/cluster_cp.state"
#define ICCOA_VEHICLE_BRIDGE_STATE        "/tmp/iccoa_touch_probe.state"
#define ICCOA_VEHICLE_CL_STATUS_PATH      "/tmp/cl_status"
#define ICCOA_VEHICLE_BRIDGE_STALE_SEC    20
#define ICCOA_VEHICLE_CL_STATUS_STALE_SEC 6
#define ICCOA_VEHICLE_HUD_FRESH_SEC       15
#define ICCOA_VEHICLE_BRIDGE_POLL_MS      200u
#define ICCOA_VEHICLE_HUD_SOURCE_NAME  "ICCOA CarLink"
#define ICCOA_VEHICLE_RAW2_DIST_SCALE  8.08f

/* UDP packet types (aligned with touareg-scrcpy & VWICCOABridge.jar) */
enum {
    ICCOA_UDP_TYPE_TAP         = 1,
    ICCOA_UDP_TYPE_RELEASE     = 3,
    ICCOA_UDP_TYPE_PRESS       = 4,
    ICCOA_UDP_TYPE_DRAG        = 5,
    ICCOA_UDP_TYPE_FLICK       = 6,
    ICCOA_UDP_TYPE_RAW2        = 14,
    ICCOA_UDP_TYPE_DOCK_HIDE   = -100,
    ICCOA_UDP_TYPE_RELEASE_ALL = -101,
    ICCOA_UDP_TYPE_POWER_OFF   = -102,
    ICCOA_UDP_TYPE_VIEW_RECT   = -103,
    ICCOA_UDP_TYPE_POWER_ON    = -104,
    ICCOA_UDP_TYPE_KEY_EVENT   = -105
};

/* VIEW_RECT g1 values */
enum {
    ICCOA_VIEW_HIDDEN_OCCLUDED = 0,
    ICCOA_VIEW_FULLSCREEN      = 1,
    ICCOA_VIEW_BIGTILE         = 2,
    ICCOA_VIEW_CUSTOM_VISIBLE  = 3
};

/* KEY_EVENT g1 actions and rel_y sources */
enum {
    ICCOA_KEY_ACTION_DOWN  = 0,
    ICCOA_KEY_ACTION_UP    = 1,
    ICCOA_KEY_ACTION_CLICK = 2
};

enum {
    ICCOA_KEY_SRC_KEYPANEL = 1, /* DSIKeyPanel ATTR_KEY2 */
    ICCOA_KEY_SRC_CARLIFE  = 2  /* DSICarlife.postButtonEvent */
};

/* Mapped gear states (numeric match with iccoa_gear_state_t in iccoa_crc_pb.h) */
enum {
    ICCOA_VEH_GEAR_UNKNOWN = 0,
    ICCOA_VEH_GEAR_PARK    = 1,
    ICCOA_VEH_GEAR_DRIVE   = 2,
    ICCOA_VEH_GEAR_REVERSE = 3,
    ICCOA_VEH_GEAR_NEUTRAL = 4
};

/* Return codes for HUD state writer */
enum {
    ICCOA_HUD_WRITTEN         = 0,
    ICCOA_HUD_SKIPPED_CARPLAY = 1,
    ICCOA_HUD_ERR             = -1
};

/* Exact 24-byte wire packet (magic + 4x int32 + 2x int16 = 24B) */
typedef struct {
    uint32_t magic;
    int32_t  type;
    int32_t  g1;
    int32_t  rel_x;
    int32_t  rel_y;
    int16_t  p1;
    int16_t  p2;
} iccoa_udp_pkt_t;

typedef struct {
    int    valid;
    int    effective_night;    /* -1=unknown, 0=day, 1=night */
    double speed_kmh;          /* vehicle speed in km/h */
    int    gear_mode;          /* raw VWTouaregPlus gearMode */
    int    iccoa_gear;         /* ICCOA_VEH_GEAR_* (0..4) */
    char   gear_str[16];       /* e.g. "P", "R", "N", "D", "S" */
    int    reverse_gear;       /* 1 if R gear active */
    int    standstill;         /* 1 if vehicle stopped */
    int    oem_override;       /* 1 if R-cam / AC / seat popup active */
    int    active_conn;        /* audioFocus.activeConn (-1 if absent) */
    int    active_ent_conn;    /* audioFocus.activeEntConn (-1 if absent) */
    int    power_off;          /* 1 if activeConn==191 && activeEntConn==0 streak */
    int    carplay_active;     /* 1 if CarPlay active (interlock!) */
} iccoa_vehicle_status_t;

/* ICCOA NotifyNavigationInfo input for HUD translation */
typedef struct {
    bool        is_navigating;
    const char *operation;     /* maneuver verb / Chinese or English turn cue */
    const char *distance;      /* numeric string, e.g. "350" or "1.2" */
    const char *distance_unit; /* e.g. "m", "米", "km", "公里" */
    const char *where;         /* target road name */
    const char *title1;        /* optional primary title / current road */
    const char *title2;        /* optional secondary title / exit info / destination */
} iccoa_hud_nav_t;

/* Callbacks */
typedef void (*iccoa_veh_status_cb_t)(void *user, const iccoa_vehicle_status_t *st);
typedef void (*iccoa_veh_touch_cb_t)(void *user, const iccoa_udp_pkt_t *pkt);
typedef void (*iccoa_veh_view_cb_t)(void *user, int view_state, int x, int y, int w, int h);
typedef void (*iccoa_veh_power_cb_t)(void *user, bool power_off, int reason, int raw_state);
typedef void (*iccoa_veh_dock_hide_cb_t)(void *user);
typedef void (*iccoa_veh_key_cb_t)(void *user, int action, int keycode, int source, int press_ms, int raw_state);

typedef struct {
    int                      plus_http_port;    /* <=0 -> 6030 */
    int                      udp_port;          /* <=0 -> 50431 */
    const char              *hud_state_path;    /* NULL -> "/tmp/cluster_cp.state" */
    const char              *bridge_state_path; /* NULL -> "/tmp/iccoa_touch_probe.state" */
    const char              *cl_status_path;    /* NULL -> "/tmp/cl_status" */
    iccoa_veh_status_cb_t    on_status;
    iccoa_veh_touch_cb_t     on_touch;
    iccoa_veh_view_cb_t      on_view_rect;
    iccoa_veh_power_cb_t     on_power;
    iccoa_veh_dock_hide_cb_t on_dock_hide;
    iccoa_veh_key_cb_t       on_key_event;
    void                    *user;
} iccoa_vehicle_config_t;

typedef struct {
    uint64_t udp_pkts_rx;
    uint64_t udp_pkts_coalesced;
    uint64_t udp_key_events;
    uint64_t status_polls_ok;
    uint64_t status_polls_err;
    uint64_t hud_writes;
    uint64_t hud_skips_carplay;
    int      hud_owned;
} iccoa_vehicle_stats_t;

typedef struct iccoa_vehicle iccoa_vehicle_t;

/* Lifecycle */
iccoa_vehicle_t *iccoa_vehicle_create(const iccoa_vehicle_config_t *cfg);
void             iccoa_vehicle_destroy(iccoa_vehicle_t *ctx);

/* Start / stop background threads (1Hz :6030/status poller + UDP :50431 receiver) */
int  iccoa_vehicle_start(iccoa_vehicle_t *ctx);
void iccoa_vehicle_stop(iccoa_vehicle_t *ctx);

/* Pure JSON parser for VWTouaregPlus /status payload (also unit-testable offline) */
int  iccoa_vehicle_parse_status_json(const char *json, iccoa_vehicle_status_t *out);

/* Perform one synchronous poll of http://127.0.0.1:6030/status + bridge state file */
int  iccoa_vehicle_poll_status_once(iccoa_vehicle_t *ctx, iccoa_vehicle_status_t *out);
/* Apply a raw /status JSON snapshot through the full change-detection & on_status callback pipeline */
int  iccoa_vehicle_apply_status_json(iccoa_vehicle_t *ctx, const char *json, iccoa_vehicle_status_t *out);
void iccoa_vehicle_get_status(iccoa_vehicle_t *ctx, iccoa_vehicle_status_t *out);

/* Decode & dispatch a raw 24-byte little-endian UDP packet (unit-testable offline) */
int  iccoa_vehicle_decode_udp_pkt(const uint8_t raw24[24], iccoa_udp_pkt_t *out);
void iccoa_vehicle_dispatch_udp_pkt(iccoa_vehicle_t *ctx, const iccoa_udp_pkt_t *pkt);

/* Expand Touareg RAW2 (center x,y + inter-finger dist p1 + azimuth deg p2) into two finger coords.
 * Uses nearest-neighbor squared-distance matching against previous active finger coords to prevent
 * trackID0/trackID1 swaps across the 0/180 deg azimuth wraparound. */
void iccoa_vehicle_expand_raw2(int rel_x, int rel_y, int16_t p1, int16_t p2,
                               int canvas_w, int canvas_h, float dist_scale,
                               int *x0, int *y0, int *x1, int *y1);

/* Reset RAW2 dual-finger nearest-neighbor tracking state (auto-called on single-touch / release) */
void iccoa_vehicle_reset_raw2_track(void);

/* ---- HUD /tmp/cluster_cp.state Writer & CarPlay Interlock ---- */

/* Explicit CarPlay interlock hint (e.g. from test or manual override) */
void iccoa_vehicle_set_carplay_active(iccoa_vehicle_t *ctx, bool active);

/* Passive physical USB Apple (0x05AC) presence flag (0ms wired CarPlay yield) */
void iccoa_vehicle_set_usb_apple_present(iccoa_vehicle_t *ctx, bool present);
bool iccoa_vehicle_is_usb_apple_present(iccoa_vehicle_t *ctx);

/* Check whether real CarPlay is currently active (usb_apple || bridge || plus_session || hint).
 * Bridge state file read is throttled to ICCOA_VEHICLE_BRIDGE_POLL_MS (200ms); usb_apple/hint/plus
 * take effect at 0ms latency. Stale /tmp/cluster_cp.state only interlocks HUD writes. */
bool iccoa_vehicle_is_carplay_active(iccoa_vehicle_t *ctx);

/* Force next iccoa_vehicle_is_carplay_active() call to re-read bridge state immediately (bypassing 200ms cache). */
void iccoa_vehicle_invalidate_bridge_cache(iccoa_vehicle_t *ctx);

/* Translate ICCOA operation/distance to VWClusterNav iAP2 maneuver type & meters (testable helper) */
int  iccoa_hud_map_operation(const char *operation, const char *fallback_title,
                             uint32_t *out_iap_type, uint32_t *out_junction_type);
int  iccoa_hud_map_operation_ex(const char *operation, const char *fallback_title,
                                const char *fallback_where,
                                uint32_t *out_iap_type, uint32_t *out_junction_type,
                                bool *out_matched);
uint32_t iccoa_hud_parse_distance_meters(const char *distance, const char *unit);

/* Format VWClusterNav_v6 cluster_cp.state text into caller buffer (returns byte length or <0) */
int  iccoa_hud_format_state(const iccoa_hud_nav_t *nav, char *out_buf, size_t cap);

/* Write ICCOA NotifyNavigationInfo to /tmp/cluster_cp.state via single QNX RAMFS-safe write().
 * Checks CarPlay interlock first; returns ICCOA_HUD_WRITTEN (0), ICCOA_HUD_SKIPPED_CARPLAY (1), or <0. */
int  iccoa_hud_update_nav(iccoa_vehicle_t *ctx, const iccoa_hud_nav_t *nav);

/* Clear HUD state on navigation end / disconnect ONLY if currently owned by ICCOA CarLink */
int  iccoa_hud_clear(iccoa_vehicle_t *ctx);

void iccoa_vehicle_get_stats(iccoa_vehicle_t *ctx, iccoa_vehicle_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_VEHICLE_H */
