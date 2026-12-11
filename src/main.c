/**
 * @file main.c
 * @brief touareg_iccoacd — Native QNX 6.6 Wired USB AOA ICCOA CarLink Daemon
 *        for VW Touareg CR7 (MH2p_CN_VWG36_P2878) & Samsung Galaxy S26 Ultra.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"
#include "iccoa_crypto.h"
#include "iccoa_mpegts.h"
#include "iccoa_nvdec.h"
#include "iccoa_audio.h"
#include "iccoa_vehicle.h"
#include "iccoa_usb_aoa.h"
#include "iccoa_cluster_shm.h"
#include "iccoa_session.h"

#define TAG "MAIN"

#define TOUAREG_ICCOA_VERSION    ICCOA_DAEMON_VERSION
#define ICCOA_PID_FILE           "/tmp/iccoa_daemon.pid"
#define ICCOA_STOP_FLAG_FILE     "/tmp/iccoa_stop"

/* ============================================================================
 * 1. Signals, PID File & Active Session Routing Lock
 * ============================================================================ */

static volatile sig_atomic_t g_stop_requested = 0;

static void on_term_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static bool stop_flag_exists(void) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(ICCOA_STOP_FLAG_FILE);
    return (attr != INVALID_FILE_ATTRIBUTES);
#else
    struct stat st;
    return (stat(ICCOA_STOP_FLAG_FILE, &st) == 0);
#endif
}

static bool should_stop(void) {
    return g_stop_requested != 0 || stop_flag_exists();
}

static bool main_stop_check_cb(void *user) {
    (void)user;
    return should_stop();
}

static void write_pid_file(const char *path) {
    char buf[32];
#ifdef _WIN32
    int pid = _getpid();
    snprintf(buf, sizeof(buf), "%d\n", pid);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        (void)fwrite(buf, 1, strlen(buf), fp);
        fclose(fp);
    }
#else
    pid_t pid = getpid();
    snprintf(buf, sizeof(buf), "%ld\n", (long)pid);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, strlen(buf));
        (void)fchmod(fd, 0644);
        close(fd);
        (void)chmod(path, 0644);
    }
#endif
}

static void remove_file_safe(const char *path) {
#ifdef _WIN32
    (void)remove(path);
#else
    (void)unlink(path);
#endif
}

typedef struct daemon_bridge {
#ifdef _WIN32
    CRITICAL_SECTION       lock;
#else
    pthread_mutex_t        lock;
#endif
    iccoa_vehicle_t       *vehicle;
    iccoa_session_t       *active_sess;
    iccoa_vehicle_status_t last_status;
    bool                   has_last_status;
} daemon_bridge_t;

static void bridge_lock(daemon_bridge_t *b) {
#ifdef _WIN32
    EnterCriticalSection(&b->lock);
#else
    pthread_mutex_lock(&b->lock);
#endif
}

static void bridge_unlock(daemon_bridge_t *b) {
#ifdef _WIN32
    LeaveCriticalSection(&b->lock);
#else
    pthread_mutex_unlock(&b->lock);
#endif
}

static void veh_cb_status(void *user, const iccoa_vehicle_status_t *st) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !st) return;
    bridge_lock(b);
    b->last_status     = *st;
    b->has_last_status = true;
    if (b->active_sess) {
        iccoa_session_on_vehicle_status(b->active_sess, st);
    }
    bridge_unlock(b);
}

static void veh_cb_touch(void *user, const iccoa_udp_pkt_t *pkt) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !pkt) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_touch(b->active_sess, pkt);
    }
    bridge_unlock(b);
}

static void veh_cb_view_rect(void *user, int view_state, int x, int y, int w, int h) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_view_rect(b->active_sess, view_state, x, y, w, h);
    }
    bridge_unlock(b);
}

static void veh_cb_power(void *user, bool power_off, int reason, int raw_state) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_power(b->active_sess, power_off, reason, raw_state);
    }
    bridge_unlock(b);
}

static void veh_cb_dock_hide(void *user) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_view_rect(b->active_sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    }
    bridge_unlock(b);
}

static void veh_cb_key_event(void *user, int action, int keycode, int source,
                             int press_ms, int raw_state) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_key_event(b->active_sess, action, keycode, source, press_ms, raw_state);
    }
    bridge_unlock(b);
}

/* P0-3 + P0-B FIX (v1.2): Invoked on the single-threaded QNX libusbdi eventloop thread!
 * STRICTLY NEVER call iccoa_session_on_vehicle_status() or trigger any async USB Bulk OUT
 * here (would self-deadlock eventloop waiting for qnx_tx_urb_cb for 5.5s-11s!).
 * Only flip vehicle's in-memory usb_apple_present flag (<1us); main thread's 5ms
 * iccoa_session_tick() checks iccoa_vehicle_is_carplay_active() and executes yield/resume
 * + Background/Foreground TX safely off the eventloop thread! */
static void usb_cb_apple_change(void *user, bool present) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !b->vehicle) return;
    iccoa_vehicle_set_usb_apple_present(b->vehicle, present);
}

/* ============================================================================
 * 2. CLI Argument Parsing
 * ============================================================================ */

static const char *wfd_stage_desc(int stage) {
    switch (stage) {
        case 0:  return "delay=800ms, audio=AAC, car_mode=1664:736@30";
        case 1:  return "delay=1500ms, audio=none, car_mode=1664:736@30";
        case 2:  return "delay=1500ms, audio=none, no-car-mode(CEA[5]=1280x720p30)";
        default: return "custom";
    }
}

static void print_version(void) {
#if defined(__QNX__) || defined(__QNXNTO__)
    const char *platform = "QNX 6.6 ARMv7 softfp (MH2p P2878)";
#elif defined(_WIN32)
    const char *platform = "Windows Host Build";
#else
    const char *platform = "POSIX Host Build";
#endif
    printf("touareg_iccoacd v%s [%s]\n", TOUAREG_ICCOA_VERSION, platform);
    printf("Protocol : ICCOA CarLink Wired USB AOA (v1.5=1281 / S26U v1.7=1793 compat, sdk=%s)\n",
           ICCOA_SDK_VERSION);
    printf("Defaults : %ux%u @ %ufps, dpi=%u, rtsp_delay=%ums, idle_flush=%ums, H.264-only (HEVC=off)\n",
           (unsigned)ICCOA_DEFAULT_VIDEO_W, (unsigned)ICCOA_DEFAULT_VIDEO_H,
           (unsigned)ICCOA_DEFAULT_FPS, (unsigned)ICCOA_DEFAULT_DPI,
           (unsigned)ICCOA_DEFAULT_RTSP_DELAY_MS, (unsigned)ICCOA_MPEGTS_IDLE_FLUSH_MS);
    printf("Audio    : paired %s(conn=%d) -> MPL6(156) [no ANN8 auto-fallback], mic=%s(fb=%s), persist=%s\n",
           ICCOA_AUDIO_DEFAULT_DEV, ICCOA_AUDIO_DEFAULT_CONN,
           ICCOA_AUDIO_MIC_DEFAULT_DEV, ICCOA_AUDIO_MIC_FALLBACK_DEV,
           ICCOA_DEFAULT_PERSIST_DIR);
    printf("Guards   : WFD settling+M6-403+M13 IDR | L1/L2 audio silence watchdog | 2.5s zombie AOA fast reset\n");
    printf("Cluster  : SHM V2 (%s, %uB) lock-free H.264 bypass + multi-brand detect + wireless CarPlay guard\n",
           CLUSTER_SHM_NAME, (unsigned)CLUSTER_SHM_V2_SIZE);
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n", prog ? prog : "touareg_iccoacd");
    printf("  --version              Print version and protocol capabilities\n");
    printf("  --probe-only           Detect phone (0x04E8 etc., skip 0x08 SSD), run AOA 51/52/53,\n");
    printf("                         verify 0x18D1:0x2D0x Interface 0 (0xFF/0xFF/0x00) and exit\n");
    printf("  --res WxH              Video & screen resolution (default %ux%u)\n",
           (unsigned)ICCOA_DEFAULT_VIDEO_W, (unsigned)ICCOA_DEFAULT_VIDEO_H);
    printf("  --dpi N                Display DPI (default %u)\n", (unsigned)ICCOA_DEFAULT_DPI);
    printf("  --fps N                Target FPS (default %u)\n", (unsigned)ICCOA_DEFAULT_FPS);
    printf("  --audio-conn N         Force DSI audio conn ID (default 0 = auto paired MPL8/167->MPL6/156, no ANN8)\n");
    printf("  --audio-dev <path>     Force ALSA playback device (default auto; e.g. /dev/snd/MPL8 or /dev/snd/MPL6)\n");
    printf("  --rtsp-delay-ms <ms>   Post-(AUTH+CONTROL) delay before RTSP(7236)/UIBC(4321) (default %u, 0..10000; locks stage)\n",
           (unsigned)ICCOA_DEFAULT_RTSP_DELAY_MS);
    printf("  --wfd-no-audio         Reply wfd_audio_codecs: none in M3 (skips WFD AAC encoder; locks stage)\n");
    printf("  --wfd-no-car-mode      Omit wfd_car_display_mode & advertise CEA[5] 1280x720p30 only (locks stage)\n");
    printf("  --persist-dir <dir>    Persistent identity/peers directory (default %s)\n",
           ICCOA_DEFAULT_PERSIST_DIR);
    printf("  --log-level N          Log verbosity 0=ERR 1=WARN 2=INFO 3=DBG 4=TRACE (default 2)\n");
    printf("  --log-path <path>      Log file path (default %s)\n", ICCOA_DEFAULT_LOG_PATH);
    printf("  -h, --help             Show this help message\n");
}

static bool parse_res_arg(const char *s, uint16_t *out_w, uint16_t *out_h) {
    if (!s || !out_w || !out_h) return false;
    unsigned w = 0, h = 0;
    if (sscanf(s, "%ux%u", &w, &h) != 2 && sscanf(s, "%uX%u", &w, &h) != 2) {
        return false;
    }
    if (w < 320u || w > 3840u || h < 240u || h > 2160u) {
        return false;
    }
    /* Align down to 16-pixel H.264 macroblock boundary */
    w &= ~15u;
    h &= ~15u;
    *out_w = (uint16_t)w;
    *out_h = (uint16_t)h;
    return true;
}

/* ============================================================================
 * 3. Main Daemon Entry Point
 * ============================================================================ */

int main(int argc, char **argv) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);

    bool probe_only = false;
    uint32_t probe_timeout_ms = 30000u;
    int audio_conn_id = 0; /* 0 -> auto strict paired fallback MPL8/167 -> MPL6/156 (no ANN8!) */
    const char *audio_dev = "auto";
    bool cli_wfd_override = false;
    uint32_t cli_rtsp_delay_ms = ICCOA_DEFAULT_RTSP_DELAY_MS;
    bool cli_wfd_no_audio = false;
    bool cli_wfd_no_car_mode = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            print_version();
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--probe-only") == 0) {
            probe_only = true;
        } else if (strcmp(argv[i], "--res") == 0 && i + 1 < argc) {
            uint16_t w = 0, h = 0;
            if (!parse_res_arg(argv[++i], &w, &h)) {
                fprintf(stderr, "Invalid --res value (expected WxH, e.g. 1664x736)\n");
                return 2;
            }
            cfg.video_w  = w;
            cfg.video_h  = h;
            cfg.screen_w = w;
            cfg.screen_h = h;
        } else if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) {
            int dpi = atoi(argv[++i]);
            if (dpi < 80 || dpi > 640) {
                fprintf(stderr, "Invalid --dpi value (80..640)\n");
                return 2;
            }
            cfg.dpi      = (uint16_t)dpi;
            cfg.real_dpi = (uint16_t)dpi;
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            int fps = atoi(argv[++i]);
            if (fps < 15 || fps > 120) {
                fprintf(stderr, "Invalid --fps value (15..120)\n");
                return 2;
            }
            cfg.fps = (uint8_t)fps;
        } else if (strcmp(argv[i], "--audio-conn") == 0 && i + 1 < argc) {
            int conn = atoi(argv[++i]);
            if (conn < 0 || conn > 512) {
                fprintf(stderr, "Invalid --audio-conn value (0=auto, or positive DSI conn ID)\n");
                return 2;
            }
            audio_conn_id = conn;
        } else if (strcmp(argv[i], "--audio-dev") == 0 && i + 1 < argc) {
            audio_dev = argv[++i];
        } else if (strcmp(argv[i], "--rtsp-delay-ms") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            char *endp = NULL;
            unsigned long v = strtoul(arg, &endp, 10);
            if (!arg[0] || !endp || *endp != '\0' || v > 10000ul) {
                fprintf(stderr, "Invalid --rtsp-delay-ms value (0..10000)\n");
                return 2;
            }
            cli_rtsp_delay_ms = (uint32_t)v;
            cli_wfd_override  = true;
        } else if (strcmp(argv[i], "--wfd-no-audio") == 0) {
            cli_wfd_no_audio = true;
            cli_wfd_override = true;
        } else if (strcmp(argv[i], "--wfd-no-car-mode") == 0) {
            cli_wfd_no_car_mode = true;
            cli_wfd_override    = true;
        } else if (strcmp(argv[i], "--persist-dir") == 0 && i + 1 < argc) {
            snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
            cfg.log_level = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--log-path") == 0 && i + 1 < argc) {
            snprintf(cfg.log_path, sizeof(cfg.log_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--probe-timeout") == 0 && i + 1 < argc) {
            probe_timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    /* Enforce Tegra K1 H.264-only invariant */
    cfg.support_hevc = false;
    cfg.work_modes   = ICCOA_WORK_MODE_NORMAL_CAST;

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT,  on_term_signal);
    signal(SIGTERM, on_term_signal);

    (void)iccoa_log_init(cfg.log_path, cfg.log_level, true);
    ICCOA_LOGI(TAG, "=== touareg_iccoacd v%s starting (%ux%u@%ufps dpi=%u persist=%s) ===",
               TOUAREG_ICCOA_VERSION, (unsigned)cfg.video_w, (unsigned)cfg.video_h,
               (unsigned)cfg.fps, (unsigned)cfg.dpi, cfg.persist_dir);

    /* Ensure persist_dir (/mnt/persist_new/vw_iccoa) is mounted & writable before crypto load
     * (up to 60s @ 500ms step on normal daemon boot; immediate single check on --probe-only). */
    if (cfg.persist_dir[0] != '\0') {
        uint32_t persist_attempts = 0u;
        uint32_t persist_wait_ms = probe_only ? 0u : ICCOA_PERSIST_WAIT_MAX_MS;
        int wrc = iccoa_persist_dir_wait_ready(cfg.persist_dir,
                                               persist_wait_ms,
                                               ICCOA_PERSIST_WAIT_STEP_MS,
                                               main_stop_check_cb,
                                               NULL, NULL,
                                               &persist_attempts);
        if (wrc == ICCOA_ERR_AGAIN) {
            ICCOA_LOGI(TAG, "Stop requested while waiting for persist_dir '%s' (attempts=%u)",
                       cfg.persist_dir, (unsigned)persist_attempts);
            iccoa_log_close();
            return 0;
        } else if (wrc == ICCOA_OK) {
            if (persist_attempts > 1u) {
                ICCOA_LOGI(TAG, "persist_dir '%s' became writable after %u attempts",
                           cfg.persist_dir, (unsigned)persist_attempts);
            }
        } else {
            ICCOA_LOGW(TAG, "persist_dir '%s' not writable after %u ms (%u attempts); continuing with in-memory key fallback",
                       cfg.persist_dir, (unsigned)persist_wait_ms, (unsigned)persist_attempts);
        }
    }

    /* Load or create persistent car_id, P-256 identity keypair & paired phones table */
    iccoa_crypto_ctx_t crypto;
    int rc = iccoa_crypto_init(&crypto, cfg.persist_dir);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "iccoa_crypto_init failed: %s", iccoa_err_str(rc));
        iccoa_log_close();
        return 1;
    }
    rc = iccoa_crypto_load_or_create_identity(&crypto, &cfg);
    if (rc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "Persistent identity load/save returned %s (continuing with in-memory key)",
                   iccoa_err_str(rc));
    }

    if (probe_only) {
        int prc = iccoa_usb_aoa_probe_only(&cfg, probe_timeout_ms);
        iccoa_crypto_free(&crypto);
        iccoa_log_close();
        return (prc == ICCOA_OK) ? 0 : 1;
    }

    /* Clean any stale bridge flags from an unexpected previous crash and write PID file */
    remove_file_safe(ICCOA_FLAG_INTERCEPT);
    remove_file_safe(ICCOA_FLAG_REQUIRE_HB);
    remove_file_safe(ICCOA_FLAG_QUIET);
    remove_file_safe(ICCOA_FLAG_NATIVE59_ENABLE);
    remove_file_safe(ICCOA_FLAG_VIDEO_ACTIVE);
    write_pid_file(ICCOA_PID_FILE);

    /* Initialize P2878 subsystems: NVDEC, Audio (MPL8/167 paired + MIC6/MIC3), Vehicle (:6030 + UDP :50431 + HUD) */
    iccoa_nvdec_config_t nv_cfg;
    memset(&nv_cfg, 0, sizeof(nv_cfg));
    nv_cfg.win_x       = ICCOA_CENTER_WIN_X;
    nv_cfg.win_y       = ICCOA_CENTER_WIN_Y;
    nv_cfg.win_w       = ICCOA_CENTER_WIN_W;
    nv_cfg.win_h       = ICCOA_CENTER_WIN_H;
    nv_cfg.target_fps  = (int)cfg.fps;
    nv_cfg.fill_mode   = ICCOA_FILL_LETTER;
    nv_cfg.render_mode = ICCOA_RENDER_NATIVE59;
    iccoa_nvdec_t *nvdec = iccoa_nvdec_create(&nv_cfg);

    iccoa_audio_config_t au_cfg;
    memset(&au_cfg, 0, sizeof(au_cfg));
    au_cfg.playback_dev = audio_dev;
    au_cfg.dsi_conn_id  = audio_conn_id; /* 0 = auto strict paired MPL8/167->MPL6/156 (no ANN8!) */
    au_cfg.mic_dev      = ICCOA_AUDIO_MIC_DEFAULT_DEV;
    au_cfg.start_worker = 1;
    au_cfg.mic_duck_q8  = ICCOA_AUDIO_GAIN_MIC_MUTE_Q8;
    iccoa_audio_t *audio = iccoa_audio_create(&au_cfg);

    daemon_bridge_t bridge;
    memset(&bridge, 0, sizeof(bridge));
#ifdef _WIN32
    InitializeCriticalSection(&bridge.lock);
#else
    pthread_mutex_init(&bridge.lock, NULL);
#endif

    iccoa_vehicle_config_t veh_cfg;
    memset(&veh_cfg, 0, sizeof(veh_cfg));
    veh_cfg.plus_http_port = ICCOA_VEHICLE_HTTP_PORT;
    veh_cfg.udp_port       = ICCOA_VEHICLE_UDP_PORT;
    veh_cfg.on_status      = veh_cb_status;
    veh_cfg.on_touch       = veh_cb_touch;
    veh_cfg.on_view_rect   = veh_cb_view_rect;
    veh_cfg.on_power       = veh_cb_power;
    veh_cfg.on_dock_hide   = veh_cb_dock_hide;
    veh_cfg.on_key_event   = veh_cb_key_event;
    veh_cfg.user           = &bridge;

    iccoa_vehicle_t *vehicle = iccoa_vehicle_create(&veh_cfg);
    bridge.vehicle = vehicle;
    if (vehicle) {
        (void)iccoa_vehicle_start(vehicle);
    }

    iccoa_cluster_shm_t *cluster_shm = iccoa_cluster_shm_create(NULL);

    iccoa_usb_aoa_t *usb = iccoa_usb_aoa_create(&cfg);
    if (usb) {
        iccoa_usb_aoa_set_apple_cb(usb, usb_cb_apple_change, &bridge);
    }
    if (!usb || iccoa_usb_aoa_start(usb) != ICCOA_OK) {
        ICCOA_LOGE(TAG, "Failed to start QNX USB AOA host controller");
        goto cleanup;
    }
    if (vehicle) {
        iccoa_vehicle_set_usb_apple_present(vehicle, iccoa_usb_aoa_has_apple_device(usb));
    }

    ICCOA_LOGI(TAG, "Daemon ready; waiting for Samsung/Android USB AOA connection (car_id=%s, pin=%s)",
               cfg.car_id, cfg.usb_pin);

    /* Daemon-level cross-session WFD M6-403 adaptive fallback state (Stage 0 -> 1 -> 2).
     * Explicit CLI overrides (--rtsp-delay-ms / --wfd-no-audio / --wfd-no-car-mode) lock profile. */
    int  wfd_stage = cli_wfd_override
        ? (cli_wfd_no_car_mode ? 2 : (cli_wfd_no_audio ? 1 : 0))
        : 0;
    bool wfd_stage_locked = cli_wfd_override;
    if (cli_wfd_override) {
        ICCOA_LOGI(TAG, "WFD profile locked by CLI override (rtsp_delay=%ums, audio=%s, car_mode=%s)",
                   (unsigned)cli_rtsp_delay_ms,
                   cli_wfd_no_audio ? "none" : "AAC",
                   cli_wfd_no_car_mode ? "omitted(CEA5-720p30)" : "enabled");
    }

    while (!should_stop()) {
        uint32_t wait_ms = (cluster_shm && iccoa_cluster_shm_is_reconnecting(cluster_shm)) ? 200u : 500u;
        int wrc = iccoa_usb_aoa_wait_connected(usb, wait_ms);
        if (cluster_shm && (iccoa_cluster_shm_is_active(cluster_shm) ||
                            iccoa_cluster_shm_is_reconnecting(cluster_shm))) {
            bool cp_wait = (vehicle != NULL) && iccoa_vehicle_is_carplay_active(vehicle);
            iccoa_cluster_shm_tick(cluster_shm, iccoa_monotonic_ms(), cp_wait);
        }
        if (wrc != ICCOA_OK) {
            continue;
        }
        if (should_stop()) {
            break;
        }

        iccoa_transport_t tr = iccoa_usb_aoa_as_transport(usb);
        iccoa_session_options_t sopts;
        memset(&sopts, 0, sizeof(sopts));
        sopts.cfg                 = &cfg;
        sopts.crypto              = &crypto;
        sopts.nvdec               = nvdec;
        sopts.audio               = audio;
        sopts.vehicle             = vehicle;
        sopts.cluster_shm         = cluster_shm;
        sopts.probed_vid          = iccoa_usb_aoa_get_last_probed_vid(usb, iccoa_monotonic_ms());
        sopts.usb_idle_timeout_ms = ICCOA_USB_IDLE_TIMEOUT_MS;
        sopts.heartbeat_ms        = ICCOA_HEARTBEAT_INTERVAL_MS;
        sopts.wfd_profile_stage   = wfd_stage;
        if (cli_wfd_override) {
            sopts.rtsp_activate_delay_ms = cli_rtsp_delay_ms;
            sopts.wfd_disable_audio      = cli_wfd_no_audio;
            sopts.wfd_omit_car_mode      = cli_wfd_no_car_mode;
        } else if (wfd_stage == 0) {
            sopts.rtsp_activate_delay_ms = ICCOA_DEFAULT_RTSP_DELAY_MS; /* 800ms */
            sopts.wfd_disable_audio      = false;
            sopts.wfd_omit_car_mode      = false;
        } else if (wfd_stage == 1) {
            sopts.rtsp_activate_delay_ms = 1500u;
            sopts.wfd_disable_audio      = true;
            sopts.wfd_omit_car_mode      = false;
        } else {
            sopts.rtsp_activate_delay_ms = 1500u;
            sopts.wfd_disable_audio      = true;
            sopts.wfd_omit_car_mode      = true;
        }

        ICCOA_LOGI(TAG, "AOA USB transport connected -> starting ICCOA session (stage=%d locked=%d rtsp_delay=%ums audio=%s car_mode=%s)",
                   sopts.wfd_profile_stage, wfd_stage_locked ? 1 : 0,
                   (unsigned)sopts.rtsp_activate_delay_ms,
                   sopts.wfd_disable_audio ? "none" : "AAC",
                   sopts.wfd_omit_car_mode ? "omitted(CEA5-720p30)" : "enabled");

        if (audio) {
            /* v1.6 P0-1: Always reset audio route back to primary MPL8/167 on every new USB session
             * (unless explicit CLI --audio-dev/--audio-conn or /tmp/iccoa_force_audio_dev override). */
            iccoa_audio_reset_primary_route(audio);
        }

        iccoa_session_t *sess = iccoa_session_create(tr, &sopts);
        if (!sess) {
            ICCOA_LOGE(TAG, "iccoa_session_create failed");
            if (tr.ops && tr.ops->close_session) tr.ops->close_session(tr.impl);
            iccoa_sleep_ms(500u);
            continue;
        }

        bool cp_now = (vehicle != NULL) && iccoa_vehicle_is_carplay_active(vehicle);
        bridge_lock(&bridge);
        bridge.active_sess = sess;
        if (bridge.has_last_status) {
            bridge.last_status.carplay_active = cp_now ? 1 : 0;
            iccoa_session_on_vehicle_status(sess, &bridge.last_status);
        } else if (cp_now) {
            iccoa_vehicle_status_t init_st;
            memset(&init_st, 0, sizeof(init_st));
            init_st.effective_night = -1;
            init_st.active_conn     = -1;
            init_st.active_ent_conn = -1;
            init_st.carplay_active  = 1;
            iccoa_session_on_vehicle_status(sess, &init_st);
        }
        bridge_unlock(&bridge);

        while (!should_stop() && iccoa_session_is_alive(sess)) {
            int prc = iccoa_session_poll_once(sess, 5u);
            if (prc < 0) {
                break;
            }
            /* Batch-drain bursty RTP/MUX frames (up to 15 extra non-blocking frames) before tick */
            for (int burst = 0; prc > 0 && burst < 15 && !should_stop() && iccoa_session_is_alive(sess); burst++) {
                prc = iccoa_session_poll_once(sess, 0u);
            }
            if (prc < 0) {
                break;
            }
            if (iccoa_session_tick(sess, iccoa_monotonic_ms()) != ICCOA_OK) {
                break;
            }
        }

        bridge_lock(&bridge);
        bridge.active_sess = NULL;
        bridge_unlock(&bridge);

        iccoa_session_stats_t sst;
        iccoa_session_get_stats(sess, &sst);
        ICCOA_LOGI(TAG, "Session ended (stage=%d auth=%d quick=%d m6_ok=%d m6_403=%d rtsp=%d rtp=%llu "
                        "idr=%llu/%llu vloss=%llu dec_err=%llu nav=%llu mic_tx=%llu uibc=%llu acks=%llu "
                        "wd_l1=%llu wd_l2=%llu soft_rst=%d)",
                   wfd_stage, sst.auth_confirmed ? 1 : 0, sst.was_quick_reconnect ? 1 : 0,
                   sst.rtsp_m6_ok ? 1 : 0, sst.rtsp_m6_403 ? 1 : 0,
                   sst.rtsp_playing ? 1 : 0, (unsigned long long)sst.rtp_chunks_rx,
                   (unsigned long long)sst.idr_reqs_tx, (unsigned long long)sst.idr_reqs_ok,
                   (unsigned long long)sst.video_loss_events, (unsigned long long)sst.media_decrypt_errors,
                   (unsigned long long)sst.nav_info_rx, (unsigned long long)sst.mic_packets_tx,
                   (unsigned long long)sst.uibc_events_tx, (unsigned long long)sst.acks_sent,
                   (unsigned long long)sst.audio_wd_l1_triggers,
                   (unsigned long long)sst.audio_wd_l2_triggers,
                   sst.need_usb_soft_reset ? 1 : 0);
        if (audio) {
            iccoa_audio_stats_t ast;
            iccoa_audio_get_stats(audio, &ast);
            ICCOA_LOGI(TAG, "Session audio telemetry (dev=%s conn=%d ms_ent=%d muted=%d cmode=%d tel=%d "
                            "aac_dec=%llu(err=%llu) music_in=%llu ov_in=%llu pcm_KB=%llu tel_KB=%llu "
                            "call_rx=%llu tel_req=%llu/%llu yld=%llu/%llu rst=%llu "
                            "peak=%d urun=%llu write_err=%llu gdrop=%llu cdrop=%llu mic_reuse=%llu/%llu)",
                       ast.dev_name, ast.active_conn, ast.ms_ent_src, ast.user_muted,
                       ast.call_route_mode, ast.tel_focus_held,
                       (unsigned long long)ast.aac_frames_decoded, (unsigned long long)ast.aac_decode_errors,
                       (unsigned long long)ast.music_frames_in, (unsigned long long)ast.overlay_frames_in,
                       (unsigned long long)(ast.pcm_bytes_written / 1024ULL),
                       (unsigned long long)(ast.tel_pcm_bytes_written / 1024ULL),
                       (unsigned long long)ast.call_voice_rx_pkts,
                       (unsigned long long)ast.tel_probe_ok, (unsigned long long)ast.tel_probe_reqs,
                       (unsigned long long)ast.tel_hfp_yield_ok, (unsigned long long)ast.tel_hfp_yield_reqs,
                       (unsigned long long)ast.tel_hfp_restores,
                       ast.last_peak_abs,
                       (unsigned long long)ast.underruns, (unsigned long long)ast.write_errors,
                       (unsigned long long)ast.gated_drops, (unsigned long long)ast.call_yield_drops,
                       (unsigned long long)ast.mic_reuses, (unsigned long long)ast.mic_starts);
        }

        if (sst.rtsp_m6_ok) {
            if (!wfd_stage_locked) {
                wfd_stage_locked = true;
                ICCOA_LOGI(TAG, "WFD M6 SUCCEEDED at stage=%d -> locking profile for this boot",
                           wfd_stage);
            }
        } else if (!wfd_stage_locked && sst.rtsp_m6_403) {
            int prev_stage = wfd_stage;
            wfd_stage = (wfd_stage + 1) % 3;
            ICCOA_LOGW(TAG, "WFD M6 returned non-200/403 at stage=%d -> next plug will auto-switch to stage=%d (%s)",
                       prev_stage, wfd_stage, wfd_stage_desc(wfd_stage));
        }

        iccoa_session_disconnect(sess);
        iccoa_session_destroy(sess);
        if (sst.need_usb_soft_reset && tr.ops && tr.ops->reset_device) {
            /* v1.6 P1/P1-2: Run USB AOA soft reset strictly on the main thread (NEVER eventloop!)
             * before close_session() detaches u->dev, forcing S26U stopAudioRecord->startAudioRecord
             * or recovering a zombie 18d1:2d00 session without replugging the cable. */
            ICCOA_LOGW(TAG, "Session requested USB AOA soft reset -> issuing tr.ops->reset_device() on main thread");
            (void)tr.ops->reset_device(tr.impl);
        }
        if (tr.ops && tr.ops->close_session) {
            tr.ops->close_session(tr.impl);
        }

        if (!should_stop()) {
            iccoa_sleep_ms(300u);
        }
    }

    ICCOA_LOGI(TAG, "Graceful shutdown triggered (signal=%d, stop_flag=%d)",
               (int)g_stop_requested, stop_flag_exists() ? 1 : 0);

cleanup:
    if (cluster_shm) {
        iccoa_cluster_shm_release(cluster_shm);
        iccoa_cluster_shm_destroy(cluster_shm);
    }
    if (usb) {
        iccoa_usb_aoa_stop(usb);
        iccoa_usb_aoa_destroy(usb);
    }
    if (vehicle) {
        (void)iccoa_hud_clear(vehicle);
        iccoa_vehicle_stop(vehicle);
        iccoa_vehicle_destroy(vehicle);
    }
    if (audio) {
        iccoa_audio_mic_stop(audio);
        iccoa_audio_release_sync(audio);
        iccoa_audio_destroy(audio);
    }
    if (nvdec) {
        iccoa_nvdec_emergency_restore(nvdec);
        iccoa_nvdec_destroy(nvdec);
    }
#ifdef _WIN32
    DeleteCriticalSection(&bridge.lock);
#else
    pthread_mutex_destroy(&bridge.lock);
#endif
    iccoa_crypto_free(&crypto);

    remove_file_safe(ICCOA_FLAG_INTERCEPT);
    remove_file_safe(ICCOA_FLAG_REQUIRE_HB);
    remove_file_safe(ICCOA_FLAG_QUIET);
    remove_file_safe(ICCOA_FLAG_NATIVE59_ENABLE);
    remove_file_safe(ICCOA_FLAG_VIDEO_ACTIVE);
    remove_file_safe(ICCOA_PID_FILE);

    ICCOA_LOGI(TAG, "=== touareg_iccoacd stopped cleanly ===");
    iccoa_log_close();
    return 0;
}
