/**
 * @file iccoa_usb_aoa.c
 * @brief Native QNX 6.6 USB Host AOA (/lib/libusbdi.so.2) + Injectable Transport
 *        + ICCOA 8-byte BE Frame Multiplexer & Dynamic Port Routing.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#endif

#if defined(__QNX__) || defined(__QNXNTO__)
#include <sys/usbdi.h>
#include <sys/usb100.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_usb_aoa.h"

#define TAG "USB_AOA"

/* ============================================================================
 * 1. Cross-Platform Thread & Lock Primitives
 * ============================================================================ */

#ifdef _WIN32
typedef CRITICAL_SECTION   aoa_mutex_t;
typedef CONDITION_VARIABLE aoa_cond_t;
typedef HANDLE             aoa_thread_t;

static inline void aoa_mutex_init(aoa_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void aoa_mutex_destroy(aoa_mutex_t *m) { DeleteCriticalSection(m); }
static inline void aoa_mutex_lock(aoa_mutex_t *m)    { EnterCriticalSection(m); }
static inline void aoa_mutex_unlock(aoa_mutex_t *m)  { LeaveCriticalSection(m); }
static ICCOA_UNUSED inline void aoa_cond_init(aoa_cond_t *c)      { InitializeConditionVariable(c); }
static ICCOA_UNUSED inline void aoa_cond_destroy(aoa_cond_t *c)   { (void)c; }
static ICCOA_UNUSED inline void aoa_cond_signal(aoa_cond_t *c)    { WakeConditionVariable(c); }
static ICCOA_UNUSED inline void aoa_cond_broadcast(aoa_cond_t *c) { WakeAllConditionVariable(c); }
static ICCOA_UNUSED inline bool aoa_cond_timedwait(aoa_cond_t *c, aoa_mutex_t *m, uint32_t ms) {
    return SleepConditionVariableCS(c, m, (DWORD)ms) != 0;
}
#else
typedef pthread_mutex_t aoa_mutex_t;
typedef pthread_cond_t  aoa_cond_t;
typedef pthread_t       aoa_thread_t;

static inline void aoa_mutex_init(aoa_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void aoa_mutex_destroy(aoa_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void aoa_mutex_lock(aoa_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void aoa_mutex_unlock(aoa_mutex_t *m)  { pthread_mutex_unlock(m); }
static ICCOA_UNUSED inline void aoa_cond_init(aoa_cond_t *c)      { pthread_cond_init(c, NULL); }
static ICCOA_UNUSED inline void aoa_cond_destroy(aoa_cond_t *c)   { pthread_cond_destroy(c); }
static ICCOA_UNUSED inline void aoa_cond_signal(aoa_cond_t *c)    { pthread_cond_signal(c); }
static ICCOA_UNUSED inline void aoa_cond_broadcast(aoa_cond_t *c) { pthread_cond_broadcast(c); }

static ICCOA_UNUSED inline bool aoa_cond_timedwait(aoa_cond_t *c, aoa_mutex_t *m, uint32_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)((ms % 1000u) * 1000000u);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int rc = pthread_cond_timedwait(c, m, &ts);
    return (rc == 0);
}

static void aoa_set_thread_priority_qnx(int prio) {
#if defined(__QNX__) || defined(__QNXNTO__)
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    if (rc != 0) {
        ICCOA_LOGD(TAG, "pthread_setschedparam(prio=%d) rc=%d (continuing at default prio)", prio, rc);
    }
#else
    (void)prio;
#endif
}
#endif

/* ============================================================================
 * 2. Pure USB Device / Interface Filtering Helpers
 * ============================================================================ */

bool iccoa_usb_is_aoa_device(uint16_t vid, uint16_t pid) {
    if (vid != ICCOA_USB_VID_GOOGLE) {
        return false;
    }
    return pid == ICCOA_USB_PID_AOA ||
           pid == ICCOA_USB_PID_AOA_ADB ||
           pid == ICCOA_USB_PID_AOA_ALT1 ||
           pid == ICCOA_USB_PID_AOA_ALT2;
}

/* Realtek RTL8761B/BU USB Bluetooth dongle VID (owned exclusively by iccoa_ble_hci;
 * NEVER touched by USB AOA host!) */
#define ICCOA_USB_VID_REALTEK_BT     0x0BDAu

bool iccoa_usb_is_strictly_ignored_vid(uint16_t vid) {
    return vid == ICCOA_USB_VID_APPLE ||
           vid == ICCOA_USB_VID_HUAWEI ||
           vid == ICCOA_USB_VID_HONOR_HICAR ||
           vid == ICCOA_USB_VID_REALTEK_BT;
}

bool iccoa_usb_is_supported_phone_vid(uint16_t vid) {
    static const uint16_t k_vids[] = {
        ICCOA_USB_VID_SAMSUNG,
        ICCOA_USB_VID_GOOGLE,
        ICCOA_USB_VID_OPPO,
        ICCOA_USB_VID_ONEPLUS,
        ICCOA_USB_VID_REALME,
        ICCOA_USB_VID_XIAOMI,
        ICCOA_USB_VID_VIVO,
        ICCOA_USB_VID_MEIZU,
        ICCOA_USB_VID_HTC,
        ICCOA_USB_VID_HONOR,
        ICCOA_USB_VID_HONOR_NEW,
        ICCOA_USB_VID_ZTE,
        ICCOA_USB_VID_LENOVO,
        ICCOA_USB_VID_MOTOROLA,
        ICCOA_USB_VID_SONY
    };
    if (iccoa_usb_is_strictly_ignored_vid(vid)) {
        return false;
    }
    for (size_t i = 0; i < ICCOA_ARRAY_LEN(k_vids); i++) {
        if (k_vids[i] == vid) {
            return true;
        }
    }
    return false;
}

bool iccoa_usb_vid_allows_umass_aoa_probe(uint16_t vid) {
    /* vivo/iQOO (0x2D95) does not manufacture USB SSDs/flash drives, and its default
     * charge-only USB mode often exposes only a virtual driver CD-ROM (class 0x08).
     * Samsung (0x04E8) and all other VIDs remain strictly guarded against UMASS probing. */
    return vid == ICCOA_USB_VID_VIVO;
}

bool iccoa_usb_should_probe_aoa(uint16_t vid, uint16_t pid,
                                uint8_t dev_class,
                                const uint8_t *iface_classes, size_t num_ifaces) {
    /* Never touch Apple CarPlay (0x05AC), Huawei/Honor HiCar (0x12D1/0x339B),
     * USB Hubs (0x09), or already-switched AOA devices */
    if (iccoa_usb_is_strictly_ignored_vid(vid) || dev_class == 0x09u) {
        return false;
    }
    if (iccoa_usb_is_aoa_device(vid, pid)) {
        return false;
    }
    if (!iccoa_usb_is_supported_phone_vid(vid)) {
        return false;
    }
    bool allow_umass_probe = iccoa_usb_vid_allows_umass_aoa_probe(vid);
    /* Pure Mass Storage device class at device level */
    if (dev_class == 0x08u && !allow_umass_probe) {
        return false;
    }
    /* Safe fail-closed guard: if device-level class is 0 (defined per interface)
     * and we could not read any interface descriptors, NEVER blindly probe AOA! */
    if (dev_class == 0x00u && (!iface_classes || num_ifaces == 0u)) {
        return false;
    }
    /* Inspect interface classes: skip if ALL interfaces are Mass Storage (0x08),
     * protecting Samsung T7 SSD / USB flash drives (also VID 0x04E8)!
     * Exception: vivo/iQOO (0x2D95) charge-only virtual CD-ROM is safely probed via EP0 req 51. */
    if (iface_classes && num_ifaces > 0) {
        bool all_umass = true;
        for (size_t i = 0; i < num_ifaces; i++) {
            if (iface_classes[i] != 0x08u) {
                all_umass = false;
                break;
            }
        }
        if (all_umass && !allow_umass_probe) {
            return false;
        }
    }
    return true;
}

bool iccoa_usb_is_aoa_data_interface(uint8_t iface_class, uint8_t iface_subclass, uint8_t iface_proto) {
    return iface_class == 0xFFu && iface_subclass == 0xFFu && iface_proto == 0x00u;
}

int iccoa_aoa_encode_string_wire(const char *str,
                                 uint8_t *out_buf, size_t out_cap,
                                 uint32_t *out_wire_len) {
    if (!str || !out_buf || !out_wire_len) {
        return ICCOA_ERR_INVAL;
    }
    size_t len = strlen(str);
    if (len > 255u) {
        len = 255u;
    }
    size_t wire_len = len + 1u; /* STRICT AOA 1.0/2.0 & OEM gal (0x11b56c): trailing '\0' */
    if (wire_len > out_cap) {
        return ICCOA_ERR_OVERFLOW;
    }
    if (len > 0u) {
        memcpy(out_buf, str, len);
    }
    out_buf[len] = '\0';
    *out_wire_len = (uint32_t)wire_len;
    return ICCOA_OK;
}

bool iccoa_aoa_urb_status_is_ok(int io_rc, int st_rc, uint32_t status,
                                bool is_out, uint32_t req_len, uint32_t xlen) {
    if (io_rc != 0 || st_rc != 0) {
        return false;
    }
    uint32_t urb_st = status & ICCOA_USBD_URB_STATUS_MASK;
    uint32_t usb_st = status & ICCOA_USBD_USB_STATUS_MASK;
    if (urb_st != ICCOA_USBD_STATUS_CMP || usb_st != 0u) {
        return false;
    }
    if (is_out && req_len > 0u && xlen != req_len) {
        return false;
    }
    return true;
}

void iccoa_qnx_urb_classify(int st_rc, uint32_t st, uint32_t xlen,
                            size_t buf_size, iccoa_urb_class_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    uint32_t urb_st = st & ICCOA_USBD_URB_STATUS_MASK;
    uint32_t usb_st = st & ICCOA_USBD_USB_STATUS_MASK;

    bool is_cmp          = (st_rc == 0 && urb_st == ICCOA_USBD_STATUS_CMP && usb_st == 0u);
    bool is_timeout      = ((urb_st & ICCOA_USBD_STATUS_TIMEOUT) != 0u);
    bool is_aborted      = ((urb_st & ICCOA_USBD_STATUS_ABORTED) != 0u);
    bool is_noanswer     = ((urb_st & ICCOA_USBD_STATUS_DEV_NOANSWER) != 0u) ||
                           (usb_st == ICCOA_USBD_STATUS_DEV_NOANSWER);
    bool need_reset_pipe = (usb_st == ICCOA_USBD_STATUS_STALL);
    bool fatal           = (is_aborted || is_noanswer);
    bool accept_data     = (is_cmp && xlen > 0u && (size_t)xlen <= buf_size);

    out->urb_st          = urb_st;
    out->usb_st          = usb_st;
    out->is_cmp          = is_cmp;
    out->is_timeout      = is_timeout;
    out->is_aborted      = is_aborted;
    out->is_noanswer     = is_noanswer;
    out->need_reset_pipe = need_reset_pipe;
    out->fatal           = fatal;
    out->accept_data     = accept_data;
}

void iccoa_apple_usb_tracker_init(iccoa_apple_usb_tracker_t *tr) {
    if (!tr) {
        return;
    }
    memset(tr, 0, sizeof(*tr));
}

bool iccoa_apple_usb_tracker_on_insert(iccoa_apple_usb_tracker_t *tr,
                                       uint8_t path, uint8_t devno, uint16_t generation,
                                       uint16_t pid, bool *out_presence_changed) {
    if (out_presence_changed) {
        *out_presence_changed = false;
    }
    if (!tr) {
        return false;
    }

    for (size_t i = 0; i < ICCOA_USB_APPLE_MAX_DEVS; i++) {
        if (tr->devs[i].active &&
            tr->devs[i].path == path &&
            tr->devs[i].devno == devno &&
            tr->devs[i].generation == generation) {
            if (pid != 0u) {
                tr->devs[i].pid = pid;
            }
            return false;
        }
    }

    bool had_any = (tr->count > 0u);
    for (size_t i = 0; i < ICCOA_USB_APPLE_MAX_DEVS; i++) {
        if (!tr->devs[i].active) {
            tr->devs[i].active     = true;
            tr->devs[i].path       = path;
            tr->devs[i].devno      = devno;
            tr->devs[i].generation = generation;
            tr->devs[i].pid        = pid;
            tr->count++;
            if (out_presence_changed) {
                *out_presence_changed = (!had_any && tr->count > 0u);
            }
            return true;
        }
    }
    return false;
}

bool iccoa_apple_usb_tracker_on_remove(iccoa_apple_usb_tracker_t *tr,
                                       uint8_t path, uint8_t devno, uint16_t generation,
                                       uint16_t *out_pid, bool *out_presence_changed) {
    if (out_pid) {
        *out_pid = 0u;
    }
    if (out_presence_changed) {
        *out_presence_changed = false;
    }
    if (!tr || tr->count == 0u) {
        return false;
    }

    for (size_t i = 0; i < ICCOA_USB_APPLE_MAX_DEVS; i++) {
        if (tr->devs[i].active &&
            tr->devs[i].path == path &&
            tr->devs[i].devno == devno &&
            tr->devs[i].generation == generation) {
            if (out_pid) {
                *out_pid = tr->devs[i].pid;
            }
            tr->devs[i].active = false;
            tr->devs[i].pid    = 0u;
            if (tr->count > 0u) {
                tr->count--;
            }
            if (out_presence_changed) {
                *out_presence_changed = (tr->count == 0u);
            }
            return true;
        }
    }
    return false;
}

bool iccoa_apple_usb_tracker_has_any(const iccoa_apple_usb_tracker_t *tr) {
    return tr && (tr->count > 0u);
}

/* ============================================================================
 * 2b. Portable Async AOA Probe & 5s Retry Scheduler
 * ============================================================================ */

void iccoa_aoa_probe_schedule_init(iccoa_aoa_probe_sched_t *sched,
                                   uint32_t initial_delay_ms,
                                   uint32_t retry_interval_ms,
                                   uint32_t max_attempts) {
    if (!sched) {
        return;
    }
    memset(sched, 0, sizeof(*sched));
    sched->initial_delay_ms  = (initial_delay_ms > 0u)  ? initial_delay_ms  : ICCOA_AOA_INITIAL_DELAY_MS;
    sched->retry_interval_ms = (retry_interval_ms > 0u) ? retry_interval_ms : ICCOA_AOA_RETRY_INTERVAL_MS;
    sched->max_attempts      = (max_attempts > 0u)      ? max_attempts      : ICCOA_AOA_MAX_ATTEMPTS;
}

int iccoa_aoa_probe_schedule_enqueue(iccoa_aoa_probe_sched_t *sched,
                                     const iccoa_aoa_probe_dev_id_t *dev,
                                     uint64_t now_ms,
                                     bool *out_is_new) {
    if (!sched || !dev) {
        return ICCOA_ERR_INVAL;
    }
    if (out_is_new) {
        *out_is_new = false;
    }
    if (iccoa_usb_is_strictly_ignored_vid((uint16_t)dev->vendor)) {
        return ICCOA_ERR_UNSUPPORTED;
    }

    /* Deduplicate multi-interface insertion callbacks by physical device (path, devno, generation).
     * Keep up to ICCOA_AOA_MAX_IFACES_PER_SLOT fallback interfaces without resetting next_attempt_ms. */
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (s->active &&
            s->path == dev->path &&
            s->devno == dev->devno &&
            s->generation == dev->generation) {
            bool dup_iface = false;
            for (uint32_t k = 0; k < s->iface_count; k++) {
                if (s->ifaces[k].iface == dev->iface) {
                    dup_iface = true;
                    break;
                }
            }
            if (!dup_iface && s->iface_count < ICCOA_AOA_MAX_IFACES_PER_SLOT) {
                s->ifaces[s->iface_count++] = *dev;
            }
            return ICCOA_OK;
        }
    }

    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (!s->active) {
            memset(s, 0, sizeof(*s));
            s->active          = true;
            s->in_progress     = false;
            s->path            = dev->path;
            s->devno           = dev->devno;
            s->generation      = dev->generation;
            s->vid             = (uint16_t)dev->vendor;
            s->pid             = (uint16_t)dev->device;
            s->first_seen_ms   = now_ms;
            s->next_attempt_ms = now_ms + (uint64_t)sched->initial_delay_ms;
            s->attempts        = 0u;
            s->iface_count     = 1u;
            s->ifaces[0]       = *dev;
            if (out_is_new) {
                *out_is_new = true;
            }
            return ICCOA_OK;
        }
    }

    return ICCOA_ERR_OVERFLOW;
}

bool iccoa_aoa_probe_schedule_pop_due(iccoa_aoa_probe_sched_t *sched,
                                      uint64_t now_ms,
                                      iccoa_aoa_probe_slot_t *out_slot,
                                      size_t *out_slot_idx) {
    if (!sched || !out_slot) {
        return false;
    }
    size_t best_idx = ICCOA_AOA_PROBE_MAX_SLOTS;
    uint64_t best_ts = 0;

    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        const iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (!s->active || s->in_progress || s->attempts >= sched->max_attempts) {
            continue;
        }
        if (s->next_attempt_ms <= now_ms) {
            if (best_idx == ICCOA_AOA_PROBE_MAX_SLOTS || s->next_attempt_ms < best_ts) {
                best_idx = i;
                best_ts  = s->next_attempt_ms;
            }
        }
    }

    if (best_idx >= ICCOA_AOA_PROBE_MAX_SLOTS) {
        return false;
    }

    iccoa_aoa_probe_slot_t *chosen = &sched->slots[best_idx];
    chosen->in_progress = true;
    chosen->attempts++;
    *out_slot = *chosen;
    if (out_slot_idx) {
        *out_slot_idx = best_idx;
    }
    return true;
}

void iccoa_aoa_probe_schedule_complete(iccoa_aoa_probe_sched_t *sched,
                                       uint8_t path, uint8_t devno, uint16_t generation,
                                       uint64_t now_ms,
                                       iccoa_aoa_probe_result_t result) {
    if (!sched) {
        return;
    }
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (s->active &&
            s->path == path &&
            s->devno == devno &&
            s->generation == generation) {
            s->in_progress = false;
            if (result == ICCOA_AOA_PROBE_RES_PERMANENT_SKIP ||
                s->attempts >= sched->max_attempts) {
                s->active = false;
            } else {
                s->next_attempt_ms = now_ms + (uint64_t)sched->retry_interval_ms;
            }
            return;
        }
    }
}

bool iccoa_aoa_probe_schedule_cancel_device(iccoa_aoa_probe_sched_t *sched,
                                            uint8_t path, uint8_t devno, uint16_t generation) {
    if (!sched) {
        return false;
    }
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (s->active &&
            s->path == path &&
            s->devno == devno &&
            s->generation == generation) {
            s->active      = false;
            s->in_progress = false;
            return true;
        }
    }
    return false;
}

uint32_t iccoa_aoa_probe_schedule_cancel_all(iccoa_aoa_probe_sched_t *sched) {
    if (!sched) {
        return 0u;
    }
    uint32_t count = 0u;
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        if (sched->slots[i].active) {
            sched->slots[i].active      = false;
            sched->slots[i].in_progress = false;
            count++;
        }
    }
    return count;
}

bool iccoa_aoa_probe_schedule_next_wait_ms(const iccoa_aoa_probe_sched_t *sched,
                                           uint64_t now_ms,
                                           uint32_t *out_wait_ms) {
    if (!sched || !out_wait_ms) {
        return false;
    }
    bool found = false;
    uint64_t min_wait = 0;
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        const iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (!s->active || s->in_progress || s->attempts >= sched->max_attempts) {
            continue;
        }
        uint64_t rem = (s->next_attempt_ms > now_ms) ? (s->next_attempt_ms - now_ms) : 0u;
        if (!found || rem < min_wait) {
            found    = true;
            min_wait = rem;
        }
    }
    if (!found) {
        return false;
    }
    *out_wait_ms = (min_wait > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)min_wait;
    return true;
}

uint32_t iccoa_aoa_probe_schedule_pending_count(const iccoa_aoa_probe_sched_t *sched) {
    if (!sched) {
        return 0u;
    }
    uint32_t n = 0u;
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        if (sched->slots[i].active) {
            n++;
        }
    }
    return n;
}

bool iccoa_aoa_probe_schedule_is_active(const iccoa_aoa_probe_sched_t *sched,
                                        uint8_t path, uint8_t devno, uint16_t generation) {
    if (!sched) {
        return false;
    }
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        const iccoa_aoa_probe_slot_t *s = &sched->slots[i];
        if (s->active &&
            s->path == path &&
            s->devno == devno &&
            s->generation == generation) {
            return true;
        }
    }
    return false;
}

/* ============================================================================
 * 2c. Portable 2 MiB RX Ring Backpressure & 250ms 18D1:2D00 Debounce Helpers
 * ============================================================================ */

int iccoa_usb_rx_ring_init(iccoa_usb_rx_ring_t *r, size_t cap, size_t pause_free_threshold) {
    if (!r) {
        return ICCOA_ERR_INVAL;
    }
    memset(r, 0, sizeof(*r));
    size_t use_cap = (cap > 0u) ? cap : ICCOA_USB_RX_RING_CAP;
    size_t use_thr = (pause_free_threshold > 0u) ? pause_free_threshold : ICCOA_USB_RX_BACKPRESSURE_MIN_FREE;
    if (use_thr > use_cap) {
        use_thr = use_cap;
    }
    r->buf = (uint8_t *)malloc(use_cap);
    if (!r->buf) {
        return ICCOA_ERR_NOMEM;
    }
    r->cap                  = use_cap;
    r->pause_free_threshold = use_thr;
    return ICCOA_OK;
}

void iccoa_usb_rx_ring_free(iccoa_usb_rx_ring_t *r) {
    if (!r) {
        return;
    }
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

void iccoa_usb_rx_ring_reset(iccoa_usb_rx_ring_t *r) {
    if (!r) {
        return;
    }
    r->head = 0u;
    r->tail = 0u;
    r->used = 0u;
}

size_t iccoa_usb_rx_ring_free_space(const iccoa_usb_rx_ring_t *r) {
    if (!r || r->used >= r->cap) {
        return 0u;
    }
    return r->cap - r->used;
}

bool iccoa_usb_rx_ring_should_pause(const iccoa_usb_rx_ring_t *r) {
    if (!r || !r->buf) {
        return false;
    }
    return iccoa_usb_rx_ring_free_space(r) < r->pause_free_threshold;
}

size_t iccoa_usb_rx_ring_push(iccoa_usb_rx_ring_t *r, const uint8_t *src, size_t len,
                              bool *out_overflowed) {
    if (out_overflowed) {
        *out_overflowed = false;
    }
    if (!r || !r->buf || !src || len == 0u) {
        return 0u;
    }
    size_t avail = iccoa_usb_rx_ring_free_space(r);
    if (len > avail) {
        /* NEVER silently drop/overwrite unread bytes (which would corrupt 8B BE mux framing)! */
        r->overflows++;
        if (out_overflowed) {
            *out_overflowed = true;
        }
        return 0u;
    }
    size_t first = ICCOA_MIN(len, r->cap - r->tail);
    memcpy(r->buf + r->tail, src, first);
    if (len > first) {
        memcpy(r->buf, src + first, len - first);
    }
    r->tail = (r->tail + len) % r->cap;
    r->used += len;
    return len;
}

size_t iccoa_usb_rx_ring_pop(iccoa_usb_rx_ring_t *r, uint8_t *dst, size_t max_len) {
    if (!r || !r->buf || !dst || max_len == 0u || r->used == 0u) {
        return 0u;
    }
    size_t take = ICCOA_MIN(max_len, r->used);
    size_t first = ICCOA_MIN(take, r->cap - r->head);
    memcpy(dst, r->buf + r->head, first);
    if (take > first) {
        memcpy(dst + first, r->buf, take - first);
    }
    r->head = (r->head + take) % r->cap;
    r->used -= take;
    return take;
}

void iccoa_aoa_2d00_debounce_init(iccoa_aoa_2d00_debounce_t *db, uint32_t debounce_ms) {
    if (!db) {
        return;
    }
    memset(db, 0, sizeof(*db));
    db->debounce_ms = (debounce_ms > 0u) ? debounce_ms : ICCOA_AOA_2D00_DEBOUNCE_MS;
}

bool iccoa_aoa_2d00_debounce_needs_delay(uint16_t vid, uint16_t pid) {
    /* Only transient 18d1:2d00 (ADB flip glitch) is debounced; 18d1:2d01/2d04/2d05 attach at 0ms */
    return (vid == ICCOA_USB_VID_GOOGLE && pid == ICCOA_USB_PID_AOA);
}

void iccoa_aoa_2d00_debounce_arm(iccoa_aoa_2d00_debounce_t *db,
                                 const iccoa_aoa_probe_dev_id_t *dev,
                                 uint64_t now_ms) {
    if (!db || !dev) {
        return;
    }
    /* Preserve timer if same physical (path, devno, generation) re-notifies */
    if (db->pending &&
        db->dev.path == dev->path &&
        db->dev.devno == dev->devno &&
        db->dev.generation == dev->generation) {
        return;
    }
    db->pending   = true;
    db->dev       = *dev;
    db->insert_ms = now_ms;
    db->ready_ms  = now_ms + (uint64_t)(db->debounce_ms ? db->debounce_ms : ICCOA_AOA_2D00_DEBOUNCE_MS);
}

bool iccoa_aoa_2d00_debounce_on_remove(iccoa_aoa_2d00_debounce_t *db,
                                       uint8_t path, uint8_t devno, uint16_t generation) {
    if (!db || !db->pending) {
        return false;
    }
    if (db->dev.path == path &&
        db->dev.devno == devno &&
        db->dev.generation == generation) {
        db->pending = false;
        db->dropped_count++;
        return true;
    }
    return false;
}

bool iccoa_aoa_2d00_debounce_pop_ready(iccoa_aoa_2d00_debounce_t *db,
                                       uint64_t now_ms,
                                       iccoa_aoa_probe_dev_id_t *out_dev) {
    if (!db || !db->pending || now_ms < db->ready_ms) {
        return false;
    }
    if (out_dev) {
        *out_dev = db->dev;
    }
    db->pending = false;
    db->accepted_count++;
    return true;
}

bool iccoa_aoa_2d00_debounce_next_wait_ms(const iccoa_aoa_2d00_debounce_t *db,
                                          uint64_t now_ms,
                                          uint32_t *out_wait_ms) {
    if (!db || !db->pending || !out_wait_ms) {
        return false;
    }
    uint64_t rem = (db->ready_ms > now_ms) ? (db->ready_ms - now_ms) : 0u;
    *out_wait_ms = (rem > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)rem;
    return true;
}

void iccoa_aoa_2d00_debounce_cancel_all(iccoa_aoa_2d00_debounce_t *db) {
    if (!db) {
        return;
    }
    db->pending = false;
}

/* ============================================================================
 * 3. Native QNX 6.6 USB Host AOA Implementation (/lib/libusbdi.so.2)
 * ============================================================================ */

#define QNX_RX_RING_CAP ICCOA_USB_RX_RING_CAP /* 2 MiB RX DMA->consumer ring */

#if defined(__QNX__) || defined(__QNXNTO__)

_Static_assert(EOK == 0, "QNX EOK must be 0");
_Static_assert(USBD_URB_STATUS_MASK == ICCOA_USBD_URB_STATUS_MASK, "USBD_URB_STATUS_MASK mismatch");
_Static_assert(USBD_USB_STATUS_MASK == ICCOA_USBD_USB_STATUS_MASK, "USBD_USB_STATUS_MASK mismatch");
_Static_assert(USBD_STATUS_CMP == ICCOA_USBD_STATUS_CMP, "USBD_STATUS_CMP mismatch");
_Static_assert(USBD_STATUS_CMP_ERR == ICCOA_USBD_STATUS_CMP_ERR, "USBD_STATUS_CMP_ERR mismatch");
_Static_assert(USBD_STATUS_TIMEOUT == ICCOA_USBD_STATUS_TIMEOUT, "USBD_STATUS_TIMEOUT mismatch");
_Static_assert(USBD_STATUS_ABORTED == ICCOA_USBD_STATUS_ABORTED, "USBD_STATUS_ABORTED mismatch");
_Static_assert(USBD_STATUS_STALL == ICCOA_USBD_STATUS_STALL, "USBD_STATUS_STALL mismatch");
_Static_assert(USBD_STATUS_DEV_NOANSWER == ICCOA_USBD_STATUS_DEV_NOANSWER, "USBD_STATUS_DEV_NOANSWER mismatch");
_Static_assert(USBD_TIME_INFINITY == ICCOA_USBD_TIME_INFINITY, "USBD_TIME_INFINITY mismatch");

typedef struct qnx_urb_slot {
    struct iccoa_usb_aoa *owner;
    struct usbd_urb      *urb;
    uint8_t              *dma_buf;
    size_t                buf_size;
    uint32_t              slot_idx;
    bool                  in_flight;
    bool                  parked; /* RX backpressure: deferred resubmission, NOT counted in rx_inflight */
    bool                  done;
    int                   st_rc;
    uint32_t              status;
    uint32_t              xfer_len;
} qnx_urb_slot_t;

struct iccoa_usb_aoa {
    iccoa_config_t           cfg;
    iccoa_usb_aoa_stats_t    stats;

    aoa_mutex_t              lock;
    aoa_cond_t               conn_cond;
    aoa_cond_t               rx_cond;
    aoa_cond_t               tx_cond;
    aoa_cond_t               drain_cond;
    aoa_cond_t               probe_cond;

    struct usbd_connection  *conn;
    bool                     running;
    bool                     stopping;
    bool                     closing;
    bool                     detach_pending;
    uint32_t                 reset_inflight;
    uint64_t                 last_stale_log_ms;

    /* Pure passive zero-intrusion Apple (0x05AC) physical presence tracking */
    iccoa_apple_usb_tracker_t apple_tracker;
    iccoa_usb_apple_cb_t      on_apple_usb_change;
    void                     *apple_cb_user;

    /* Independent lightweight async AOA probe + 5s retry + 2d00 debounce thread */
    aoa_thread_t              probe_thread;
    bool                      probe_thread_started;
    iccoa_aoa_probe_sched_t   probe_sched;
    iccoa_aoa_2d00_debounce_t aoa_2d00_db;

    /* Pre-AOA phone VID cache (30s TTL across 0xXXXX -> 0x18D1:2D0x switch) */
    uint16_t                  last_probed_vid;
    uint64_t                  last_probed_vid_ms;

    /* Active AOA device state */
    struct usbd_device      *dev;
    usbd_device_instance_t   dev_inst;
    struct usbd_pipe        *pipe_in;
    struct usbd_pipe        *pipe_out;
    bool                     attached;
    bool                     unplugged;

    /* 4 x 16,384 B async RX URBs (USBD_TIME_INFINITY) */
    qnx_urb_slot_t           rx_slots[ICCOA_USB_RX_URB_COUNT];
    uint32_t                 rx_inflight;
    uint32_t                 rx_parked_count;

    /* 4 x 16,384 B concurrent TX DMA slots */
    qnx_urb_slot_t           tx_slots[ICCOA_USB_TX_URB_COUNT];
    uint32_t                 tx_inflight;

    /* 2 MiB ring buffer between USBDI completion callback and read_bulk() with NAK backpressure */
    iccoa_usb_rx_ring_t      rx_ring;
};

static struct iccoa_usb_aoa *g_qnx_usb_inst = NULL;

static void qnx_dev_id_from_inst(const usbd_device_instance_t *inst, iccoa_aoa_probe_dev_id_t *out) {
    memset(out, 0, sizeof(*out));
    out->path       = inst->path;
    out->devno      = inst->devno;
    out->generation = inst->generation;
    out->vendor     = inst->ident.vendor;
    out->device     = inst->ident.device;
    out->dclass     = inst->ident.dclass;
    out->subclass   = inst->ident.subclass;
    out->protocol   = inst->ident.protocol;
    out->config     = inst->config;
    out->iface      = inst->iface;
    out->alternate  = inst->alternate;
}

static void qnx_inst_from_dev_id(const iccoa_aoa_probe_dev_id_t *id, usbd_device_instance_t *out) {
    memset(out, 0, sizeof(*out));
    out->path           = id->path;
    out->devno          = id->devno;
    out->generation     = id->generation;
    out->ident.vendor   = id->vendor;
    out->ident.device   = id->device;
    out->ident.dclass   = id->dclass;
    out->ident.subclass = id->subclass;
    out->ident.protocol = id->protocol;
    out->config         = id->config;
    out->iface          = id->iface;
    out->alternate      = id->alternate;
}

static int qnx_vendor_ctrl_sync(struct usbd_pipe *ep0, uint32_t dir_flag,
                                uint16_t request, uint16_t value, uint16_t index,
                                void *dma_buf, uint32_t len, uint32_t *out_len) {
    struct usbd_urb *urb = usbd_alloc_urb(NULL);
    if (!urb) {
        ICCOA_LOGE(TAG, "AOA ctrl req=%u idx=%u len=%u: usbd_alloc_urb failed (ENOMEM)",
                   (unsigned)request, (unsigned)index, (unsigned)len);
        return ICCOA_ERR_NOMEM;
    }
    /* STRICT alignment with P2878 io-usb @ 0x804f5a0, gal @ 0x11b588 & mediaconnector @ 0x65b8:
     * rtype is ALWAYS 0x40 (USB_TYPE_VENDOR | USB_RECIPIENT_DEVICE) for both IN and OUT;
     * direction comes solely from flags (URB_DIR_IN=0x01 / URB_DIR_OUT=0x02) | URB_SHORT_XFER_OK. */
    uint16_t rtype = (uint16_t)(USB_TYPE_VENDOR | USB_RECIPIENT_DEVICE);
    uint32_t flags = dir_flag | URB_SHORT_XFER_OK;
    int setup_rc = usbd_setup_vendor(urb, flags, request, rtype, value, index, dma_buf, len);
    if (setup_rc != EOK) {
        ICCOA_LOGE(TAG, "AOA ctrl req=%u idx=%u len=%u: usbd_setup_vendor(flags=0x%x, rtype=0x%02x) rc=%d",
                   (unsigned)request, (unsigned)index, (unsigned)len,
                   (unsigned)flags, (unsigned)rtype, setup_rc);
        usbd_free_urb(urb);
        return ICCOA_ERR_IO;
    }
    int rc = usbd_io(urb, ep0, NULL, NULL, ICCOA_USB_CTRL_TIMEOUT_MS);
    uint32_t st = 0;
    uint32_t xlen = 0;
    int st_rc = usbd_urb_status(urb, &st, &xlen);
    usbd_free_urb(urb);
    if (out_len) {
        *out_len = xlen;
    }
    ICCOA_LOGI(TAG, "AOA ctrl req=%u idx=%u len=%u -> rc=%d st_rc=%d st=0x%08x xlen=%u",
               (unsigned)request, (unsigned)index, (unsigned)len,
               rc, st_rc, (unsigned)st, (unsigned)xlen);

    bool is_out = ((dir_flag & 0x3u) == URB_DIR_OUT);
    if (!iccoa_aoa_urb_status_is_ok(rc, st_rc, st, is_out, len, xlen)) {
        ICCOA_LOGW(TAG, "AOA ctrl req=%u idx=%u REJECTED: rc=%d st_rc=%d st=0x%08x xlen=%u (expected%s=%u)",
                   (unsigned)request, (unsigned)index, rc, st_rc, (unsigned)st, (unsigned)xlen,
                   is_out ? " OUT" : "", (unsigned)len);
        return ICCOA_ERR_IO;
    }
    return ICCOA_OK;
}

/* Interruptible wait for aoa_probe_thread: wakes immediately if daemon stops,
 * 18D1:2D0x attaches, or the candidate device is removed/cancelled. */
static bool qnx_probe_wait_interruptible(struct iccoa_usb_aoa *u,
                                         uint8_t path, uint8_t devno, uint16_t generation,
                                         uint32_t delay_ms) {
    if (delay_ms == 0u) {
        return true;
    }
    aoa_mutex_lock(&u->lock);
    uint64_t deadline = iccoa_monotonic_ms() + (uint64_t)delay_ms;
    bool completed = true;
    for (;;) {
        if (!u->running || u->stopping || u->attached ||
            !iccoa_aoa_probe_schedule_is_active(&u->probe_sched, path, devno, generation)) {
            completed = false;
            break;
        }
        uint64_t now = iccoa_monotonic_ms();
        if (now >= deadline) {
            break;
        }
        uint32_t rem = (uint32_t)(deadline - now);
        (void)aoa_cond_timedwait(&u->probe_cond, &u->lock, rem);
    }
    aoa_mutex_unlock(&u->lock);
    return completed;
}

static iccoa_aoa_probe_result_t qnx_probe_execute_once(struct iccoa_usb_aoa *u,
                                                       const iccoa_aoa_probe_slot_t *slot) {
    uint16_t vid = slot->vid;
    uint16_t pid = slot->pid;
    uint64_t age_ms = iccoa_monotonic_ms() - slot->first_seen_ms;

    if (iccoa_usb_is_strictly_ignored_vid(vid)) {
        ICCOA_LOGI(TAG, "Refusing AOA probe on strictly ignored VID %04x:%04x (zero-intrusion)", vid, pid);
        return ICCOA_AOA_PROBE_RES_PERMANENT_SKIP;
    }

    aoa_mutex_lock(&u->lock);
    struct usbd_connection *conn = u->conn;
    u->stats.aoa_probe_attempts++;
    aoa_mutex_unlock(&u->lock);

    if (!conn) {
        ICCOA_LOGE(TAG, "AOA probe %04x:%04x attempt %u/%u: usbd_connection is NULL",
                   vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        return ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;
    }

    ICCOA_LOGI(TAG, "AOA probe attempt %u/%u on %04x:%04x (path=%u devno=%u gen=%u age=%llu ms ifaces=%u)",
               (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
               vid, pid, (unsigned)slot->path, (unsigned)slot->devno,
               (unsigned)slot->generation, (unsigned long long)age_ms,
               (unsigned)slot->iface_count);

    /* Try usbd_attach across tracked candidate interfaces (dodges single-interface EBUSY) */
    struct usbd_device *dev = NULL;
    usbd_device_instance_t attached_inst;
    memset(&attached_inst, 0, sizeof(attached_inst));
    for (uint32_t k = 0; k < slot->iface_count; k++) {
        usbd_device_instance_t try_inst;
        qnx_inst_from_dev_id(&slot->ifaces[k], &try_inst);
        errno = 0;
        int arc = usbd_attach(conn, &try_inst, 0, &dev);
        if (arc == EOK && dev) {
            attached_inst = try_inst;
            ICCOA_LOGI(TAG, "AOA probe %04x:%04x attached via iface=%u (attempt %u/%u)",
                       vid, pid, (unsigned)try_inst.iface,
                       (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
            break;
        }
        ICCOA_LOGW(TAG, "AOA probe %04x:%04x attempt %u/%u: usbd_attach(iface=%u) failed rc=%d errno=%d",
                   vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
                   (unsigned)try_inst.iface, arc, errno);
        dev = NULL;
    }

    if (!dev) {
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        return ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;
    }

    struct usbd_desc_node *dev_node = NULL;
    usbd_device_descriptor_t *ddesc = usbd_device_descriptor(dev, &dev_node);
    if (!ddesc) {
        ICCOA_LOGE(TAG, "AOA probe %04x:%04x: usbd_device_descriptor returned NULL", vid, pid);
        (void)usbd_detach(dev);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        return ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;
    }
    uint8_t dev_class = ddesc->bDeviceClass;
    ICCOA_LOGI(TAG, "  dev_desc %04x:%04x bcdUSB=0x%04x cls=0x%02x/sub=0x%02x/proto=0x%02x ep0_mps=%u cfgs=%u",
               vid, pid, (unsigned)ddesc->bcdUSB,
               (unsigned)ddesc->bDeviceClass, (unsigned)ddesc->bDeviceSubClass,
               (unsigned)ddesc->bDeviceProtocol, (unsigned)ddesc->bMaxPacketSize0,
               (unsigned)ddesc->bNumConfigurations);

    /* Collect ALL interface descriptors (not capped by bNumInterfaces in case of altsettings!) */
    uint8_t iface_classes[32];
    size_t num_ifaces = 0;
    struct usbd_desc_node *cfg_node = NULL;
    uint8_t cfg_val = (uint8_t)(attached_inst.config ? attached_inst.config : 1u);
    usbd_configuration_descriptor_t *cdesc =
        usbd_configuration_descriptor(dev, cfg_val, &cfg_node);
    if (cdesc && cfg_node) {
        for (int i = 0; i < 64 && num_ifaces < ICCOA_ARRAY_LEN(iface_classes); i++) {
            struct usbd_desc_node *in = NULL;
            usbd_descriptors_t *id = usbd_parse_descriptors(dev, cfg_node, USB_DESC_INTERFACE, i, &in);
            if (!id) {
                break;
            }
            iface_classes[num_ifaces++] = id->interface.bInterfaceClass;
            ICCOA_LOGI(TAG, "  iface[%u]: num=%u alt=%u cls=0x%02x/sub=0x%02x/proto=0x%02x eps=%u",
                       (unsigned)(num_ifaces - 1u),
                       (unsigned)id->interface.bInterfaceNumber,
                       (unsigned)id->interface.bAlternateSetting,
                       (unsigned)id->interface.bInterfaceClass,
                       (unsigned)id->interface.bInterfaceSubClass,
                       (unsigned)id->interface.bInterfaceProtocol,
                       (unsigned)id->interface.bNumEndpoints);
        }
    } else {
        ICCOA_LOGW(TAG, "AOA probe %04x:%04x: usbd_configuration_descriptor(cfg=%u) returned NULL",
                   vid, pid, (unsigned)cfg_val);
    }

    if (!iccoa_usb_should_probe_aoa(vid, pid, dev_class, iface_classes, num_ifaces)) {
        if (num_ifaces > 0 && iface_classes[0] == USB_CLASS_UMASS) {
            aoa_mutex_lock(&u->lock);
            u->stats.devices_skipped_umass++;
            aoa_mutex_unlock(&u->lock);
            ICCOA_LOGI(TAG, "Skipping pure Mass Storage device %04x:%04x (SSD/flash safe)", vid, pid);
        } else {
            ICCOA_LOGW(TAG, "Device %04x:%04x rejected by AOA safety filter (dev_cls=0x%02x ifaces=%u)",
                       vid, pid, (unsigned)dev_class, (unsigned)num_ifaces);
        }
        (void)usbd_detach(dev);
        return ICCOA_AOA_PROBE_RES_PERMANENT_SKIP;
    }

    /* P0-1 FIX: QNX 6.6 stage2 libusbdi.so.2 usbd_open_pipe(dev, desc, &ep0) dereferences
     * desc->bDescriptorType WITHOUT NULL check (0x5060: ldrb r3, [r1, #1])!
     * MUST pass the valid device descriptor (bDescriptorType == USB_DESC_DEVICE == 1). */
    struct usbd_pipe *ep0 = NULL;
    uint8_t *dma = (uint8_t *)usbd_alloc(512u);
    if (!dma) {
        ICCOA_LOGE(TAG, "AOA probe %04x:%04x: usbd_alloc(512) failed (errno=%d)", vid, pid, errno);
        (void)usbd_detach(dev);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        return ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;
    }
    errno = 0;
    int orc = usbd_open_pipe(dev, (usbd_descriptors_t *)ddesc, &ep0);
    if (orc != EOK || !ep0) {
        ICCOA_LOGE(TAG, "AOA probe %04x:%04x: usbd_open_pipe(EP0) failed rc=%d errno=%d",
                   vid, pid, orc, errno);
        if (ep0) (void)usbd_close_pipe(ep0);
        usbd_free(dma);
        (void)usbd_detach(dev);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        return ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;
    }

    iccoa_aoa_probe_result_t res = ICCOA_AOA_PROBE_RES_RETRYABLE_ERR;

    /* Step 1: AOA_GET_PROTOCOL (51) */
    uint32_t xlen = 0;
    memset(dma, 0, 16);
    int crc = qnx_vendor_ctrl_sync(ep0, URB_DIR_IN, ICCOA_AOA_REQ_GET_PROTOCOL, 0, 0, dma, 2u, &xlen);
    if (crc != ICCOA_OK || xlen < 2u) {
        ICCOA_LOGW(TAG, "AOA probe %04x:%04x attempt %u/%u: GET_PROTOCOL(51) failed rc=%d xlen=%u",
                   vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
                   crc, (unsigned)xlen);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        goto out_detach;
    }
    uint16_t aoa_ver = iccoa_rd_le16(dma);
    if (aoa_ver < 1u) {
        ICCOA_LOGW(TAG, "AOA probe %04x:%04x attempt %u/%u: GET_PROTOCOL(51) returned unsupported version=%u",
                   vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS, (unsigned)aoa_ver);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        goto out_detach;
    }
    ICCOA_LOGI(TAG, "Device %04x:%04x supports AOA v%u; pacing %ums then sending 6 NUL-terminated ICCOA strings...",
               vid, pid, (unsigned)aoa_ver, (unsigned)ICCOA_AOA_AFTER_GET_PROTO_MS);

    if (!qnx_probe_wait_interruptible(u, slot->path, slot->devno, slot->generation,
                                      ICCOA_AOA_AFTER_GET_PROTO_MS)) {
        ICCOA_LOGI(TAG, "AOA probe %04x:%04x cancelled after GET_PROTOCOL(51)", vid, pid);
        goto out_detach;
    }

    /* Step 2: AOA_SEND_STRING (52), index 0..5, NUL-terminated UTF-8 (wire_len = len + 1, OEM gal 0x11b56c) */
    char serial_buf[256];
    int slen = iccoa_config_format_aoa_serial(&u->cfg, serial_buf, sizeof(serial_buf));
    if (slen <= 0) {
        ICCOA_LOGE(TAG, "iccoa_config_format_aoa_serial failed (rc=%d)", slen);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        goto out_detach;
    }
    const char *strings[6] = {
        ICCOA_AOA_MANUFACTURER,
        ICCOA_AOA_MODEL,
        ICCOA_AOA_DESCRIPTION,
        ICCOA_AOA_VERSION,
        ICCOA_AOA_URI,
        serial_buf
    };
    for (uint16_t idx = 0; idx < 6u; idx++) {
        uint32_t wire_len = 0;
        if (iccoa_aoa_encode_string_wire(strings[idx], dma, 512u, &wire_len) != ICCOA_OK) {
            ICCOA_LOGE(TAG, "iccoa_aoa_encode_string_wire idx=%u failed on %04x:%04x",
                       (unsigned)idx, vid, pid);
            aoa_mutex_lock(&u->lock);
            u->stats.aoa_probe_failures++;
            aoa_mutex_unlock(&u->lock);
            goto out_detach;
        }
        int s52_rc = qnx_vendor_ctrl_sync(ep0, URB_DIR_OUT, ICCOA_AOA_REQ_SEND_STRING,
                                          0, idx, dma, wire_len, NULL);
        if (s52_rc != ICCOA_OK) {
            ICCOA_LOGE(TAG, "AOA_SEND_STRING(52) idx=%u wire_len=%u failed rc=%d on %04x:%04x (attempt %u/%u)",
                       (unsigned)idx, (unsigned)wire_len, s52_rc, vid, pid,
                       (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
            aoa_mutex_lock(&u->lock);
            u->stats.aoa_probe_failures++;
            aoa_mutex_unlock(&u->lock);
            goto out_detach;
        }
        if (idx < 5u) {
            if (!qnx_probe_wait_interruptible(u, slot->path, slot->devno, slot->generation,
                                              ICCOA_AOA_BETWEEN_STRINGS_MS)) {
                ICCOA_LOGI(TAG, "AOA probe %04x:%04x cancelled during SEND_STRING idx=%u",
                           vid, pid, (unsigned)idx);
                goto out_detach;
            }
        }
    }

    if (!qnx_probe_wait_interruptible(u, slot->path, slot->devno, slot->generation,
                                      ICCOA_AOA_BEFORE_START_MS)) {
        ICCOA_LOGI(TAG, "AOA probe %04x:%04x cancelled before AOA_START(53)", vid, pid);
        goto out_detach;
    }

    /* Step 3: AOA_START (53) -> pass valid DMA buffer pointer with len=0 (usbd_setup_vendor calls usbd_mphys!) */
    if (vid != 0u && vid != ICCOA_USB_VID_GOOGLE) {
        aoa_mutex_lock(&u->lock);
        u->last_probed_vid       = vid;
        u->last_probed_vid_ms    = iccoa_monotonic_ms();
        u->stats.last_probed_vid = vid;
        aoa_mutex_unlock(&u->lock);
    }
    int s53_rc = qnx_vendor_ctrl_sync(ep0, URB_DIR_OUT, ICCOA_AOA_REQ_START, 0, 0, dma, 0u, NULL);
    if (s53_rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "AOA_START(53) failed rc=%d on %04x:%04x (attempt %u/%u)",
                   s53_rc, vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
        aoa_mutex_lock(&u->lock);
        u->stats.aoa_probe_failures++;
        aoa_mutex_unlock(&u->lock);
        goto out_detach;
    }

    aoa_mutex_lock(&u->lock);
    u->stats.aoa_switches_sent++;
    aoa_mutex_unlock(&u->lock);
    ICCOA_LOGI(TAG, "AOA_START(53) sent to %04x:%04x (attempt %u/%u, serial=%s); holding usbd_attach for %u ms...",
               vid, pid, (unsigned)slot->attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
               serial_buf, (unsigned)ICCOA_AOA_HOLD_AFTER_START_MS);

    /* Keep usbd_attach handle resident for 300ms (or until phone disconnects/switches early) */
    bool full_hold = qnx_probe_wait_interruptible(u, slot->path, slot->devno, slot->generation,
                                                  ICCOA_AOA_HOLD_AFTER_START_MS);
    ICCOA_LOGI(TAG, "AOA_START hold done for %04x:%04x (%s) -> closing EP0 & detaching",
               vid, pid, full_hold ? "300ms elapsed" : "early wake: removed/AOA/stop");
    res = ICCOA_AOA_PROBE_RES_SENT;

out_detach:
    (void)usbd_close_pipe(ep0);
    usbd_free(dma);
    (void)usbd_detach(dev);
    return res;
}

static void qnx_detach_active_aoa(struct iccoa_usb_aoa *u);
static void qnx_try_attach_aoa_device(struct iccoa_usb_aoa *u,
                                      struct usbd_connection *conn,
                                      usbd_device_instance_t *inst);

static void *qnx_probe_thread_fn(void *arg) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)arg;
    ICCOA_LOGI(TAG, "AOA async probe thread started (delay=%ums after51=%ums gap52=%ums pre53=%ums hold=%ums retry=%ums x %u, 2d00_db=%ums)",
               (unsigned)ICCOA_AOA_INITIAL_DELAY_MS,
               (unsigned)ICCOA_AOA_AFTER_GET_PROTO_MS,
               (unsigned)ICCOA_AOA_BETWEEN_STRINGS_MS,
               (unsigned)ICCOA_AOA_BEFORE_START_MS,
               (unsigned)ICCOA_AOA_HOLD_AFTER_START_MS,
               (unsigned)ICCOA_AOA_RETRY_INTERVAL_MS,
               (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
               (unsigned)ICCOA_AOA_2D00_DEBOUNCE_MS);

    for (;;) {
        iccoa_aoa_probe_slot_t job;
        iccoa_aoa_probe_dev_id_t ready_2d00;
        size_t slot_idx = 0;
        bool have_job = false;
        bool have_2d00 = false;
        bool need_detach = false;
        struct usbd_connection *conn_local = NULL;

        aoa_mutex_lock(&u->lock);
        while (u->running && !u->stopping) {
            if (u->detach_pending && !u->closing) {
                need_detach = true;
                break;
            }
            if (u->attached) {
                (void)iccoa_aoa_probe_schedule_cancel_all(&u->probe_sched);
                iccoa_aoa_2d00_debounce_cancel_all(&u->aoa_2d00_db);
            }
            uint64_t now = iccoa_monotonic_ms();
            if (!u->attached && !u->closing && u->dev == NULL &&
                iccoa_aoa_2d00_debounce_pop_ready(&u->aoa_2d00_db, now, &ready_2d00)) {
                conn_local = u->conn;
                have_2d00 = true;
                break;
            }
            if (iccoa_aoa_probe_schedule_pop_due(&u->probe_sched, now, &job, &slot_idx)) {
                have_job = true;
                break;
            }
            uint32_t wait_ms = 500u;
            uint32_t w_probe = 500u;
            uint32_t w_2d00 = 500u;
            if (iccoa_aoa_probe_schedule_next_wait_ms(&u->probe_sched, now, &w_probe) && w_probe < wait_ms) {
                wait_ms = w_probe;
            }
            if (!u->attached && !u->closing && u->dev == NULL &&
                iccoa_aoa_2d00_debounce_next_wait_ms(&u->aoa_2d00_db, now, &w_2d00) && w_2d00 < wait_ms) {
                wait_ms = w_2d00;
            }
            if (wait_ms == 0u) {
                continue;
            }
            (void)aoa_cond_timedwait(&u->probe_cond, &u->lock, wait_ms);
        }
        bool active_run = (u->running && !u->stopping);
        aoa_mutex_unlock(&u->lock);

        if (!active_run) {
            break;
        }
        if (need_detach) {
            /* P0-A FIX (v1.2): Execute AOA teardown on probe thread (non-eventloop)
             * so libusbdi eventloop remains free to drain all 0x0a000000 ABORTED URB callbacks! */
            qnx_detach_active_aoa(u);
            continue;
        }
        if (have_2d00) {
            if (conn_local) {
                usbd_device_instance_t inst2d00;
                qnx_inst_from_dev_id(&ready_2d00, &inst2d00);
                ICCOA_LOGI(TAG, "18d1:2d00 stable for %ums (path=%u devno=%u gen=%u) -> attaching AOA",
                           (unsigned)ICCOA_AOA_2D00_DEBOUNCE_MS,
                           (unsigned)inst2d00.path, (unsigned)inst2d00.devno,
                           (unsigned)inst2d00.generation);
                qnx_try_attach_aoa_device(u, conn_local, &inst2d00);
            }
            continue;
        }
        if (!have_job) {
            break;
        }

        iccoa_aoa_probe_result_t res = qnx_probe_execute_once(u, &job);

        aoa_mutex_lock(&u->lock);
        uint64_t done_ms = iccoa_monotonic_ms();
        iccoa_aoa_probe_schedule_complete(&u->probe_sched,
                                          job.path, job.devno, job.generation,
                                          done_ms, res);
        bool will_retry = iccoa_aoa_probe_schedule_is_active(
            &u->probe_sched, job.path, job.devno, job.generation);
        aoa_mutex_unlock(&u->lock);

        if (will_retry) {
            ICCOA_LOGI(TAG, "AOA probe %04x:%04x attempt %u/%u done (%s); next retry in %u ms unless 18D1:2D0x attaches or device disconnects",
                       job.vid, job.pid, (unsigned)job.attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
                       (res == ICCOA_AOA_PROBE_RES_SENT) ? "SENT" : "ERR",
                       (unsigned)ICCOA_AOA_RETRY_INTERVAL_MS);
        } else if (res != ICCOA_AOA_PROBE_RES_PERMANENT_SKIP && job.attempts >= ICCOA_AOA_MAX_ATTEMPTS) {
            ICCOA_LOGW(TAG, "AOA probe %04x:%04x exhausted %u/%u attempts without 18D1:2D0x re-enumeration",
                       job.vid, job.pid, (unsigned)job.attempts, (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
        }
    }

    ICCOA_LOGI(TAG, "AOA async probe thread stopped");
    return NULL;
}

/* Non-blocking (<1ms) candidate phone enqueue called from libusbdi qnx_cb_insertion */
static void qnx_enqueue_phone_probe(struct iccoa_usb_aoa *u,
                                    struct usbd_connection *conn,
                                    const usbd_device_instance_t *inst) {
    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;

    /* Defense-in-depth: NEVER enqueue Apple (0x05AC) or Huawei/Honor HiCar (0x12D1/0x339B)! */
    if (iccoa_usb_is_strictly_ignored_vid(vid)) {
        return;
    }

    /* Fast pre-attach guard: skip Mass Storage (0x08, e.g. Samsung T7 SSD) and Hubs (0x09)
     * BEFORE scheduling so we never race with devb-umass!
     * Exception: vivo/iQOO (0x2D95) default charge-only mode may expose only a virtual driver
     * CD-ROM (0x08); allow it through to read-only AOA_GET_PROTOCOL(51) probing. */
    if (inst->ident.dclass == USB_CLASS_UMASS) {
        if (!iccoa_usb_vid_allows_umass_aoa_probe(vid)) {
            aoa_mutex_lock(&u->lock);
            u->stats.devices_skipped_umass++;
            aoa_mutex_unlock(&u->lock);
            ICCOA_LOGI(TAG, "Fast-skipping Mass Storage interface on %04x:%04x (SSD/flash safe)", vid, pid);
            return;
        }
        ICCOA_LOGI(TAG, "Allowing Mass Storage/CD-ROM interface on vivo/iQOO %04x:%04x for read-only AOA_GET_PROTOCOL(51) probe",
                   vid, pid);
    }
    if (inst->ident.dclass == USB_CLASS_HUB) {
        return;
    }

    iccoa_aoa_probe_dev_id_t dev_id;
    qnx_dev_id_from_inst(inst, &dev_id);

    aoa_mutex_lock(&u->lock);
    if (!u->conn && conn) {
        u->conn = conn;
    }
    if (u->stopping || u->attached) {
        aoa_mutex_unlock(&u->lock);
        return;
    }
    uint64_t now = iccoa_monotonic_ms();
    bool is_new = false;
    int rc = iccoa_aoa_probe_schedule_enqueue(&u->probe_sched, &dev_id, now, &is_new);
    if (rc == ICCOA_OK && dev_id.vendor != 0u && dev_id.vendor != ICCOA_USB_VID_GOOGLE) {
        u->last_probed_vid       = (uint16_t)dev_id.vendor;
        u->last_probed_vid_ms    = now;
        u->stats.last_probed_vid = (uint16_t)dev_id.vendor;
    }
    if (rc == ICCOA_OK && is_new) {
        aoa_cond_signal(&u->probe_cond);
    }
    aoa_mutex_unlock(&u->lock);

    if (rc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "AOA probe queue full; could not enqueue %04x:%04x (path=%u devno=%u)",
                   vid, pid, (unsigned)inst->path, (unsigned)inst->devno);
    } else if (is_new) {
        ICCOA_LOGI(TAG, "Queued AOA probe for %04x:%04x (path=%u devno=%u gen=%u iface=%u): firing in %u ms (dodging mediaconnector 4ms race, max %u x %ums)",
                   vid, pid, (unsigned)inst->path, (unsigned)inst->devno,
                   (unsigned)inst->generation, (unsigned)inst->iface,
                   (unsigned)ICCOA_AOA_INITIAL_DELAY_MS,
                   (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
                   (unsigned)ICCOA_AOA_RETRY_INTERVAL_MS);
    } else {
        ICCOA_LOGD(TAG, "Recorded sibling iface=%u on already-queued %04x:%04x (path=%u devno=%u gen=%u)",
                   (unsigned)inst->iface, vid, pid,
                   (unsigned)inst->path, (unsigned)inst->devno, (unsigned)inst->generation);
    }
}

static void qnx_rx_urb_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl);

static int qnx_submit_rx_slot_locked(struct iccoa_usb_aoa *u, qnx_urb_slot_t *slot) {
    if (!u->attached || u->closing || !u->pipe_in) {
        return ICCOA_ERR_IO;
    }
    int rc = usbd_setup_bulk(slot->urb, URB_DIR_IN | URB_SHORT_XFER_OK,
                             slot->dma_buf, (uint32_t)slot->buf_size);
    if (rc != EOK) {
        return ICCOA_ERR_IO;
    }
    slot->parked    = false;
    slot->in_flight = true;
    u->rx_inflight++;
    /* P0-2 FIX (v1.2): use USBD_TIME_INFINITY (0xFFFFFFFF, aligned with OEM gal @ 0x116502)
     * so idle Bulk IN never triggers io-usb 999ms-tick udi_timeout -> xring_reset storms;
     * idle session recovery is handled by iccoa_mux_check_watchdog() + usbd_abort_pipe(). */
    rc = usbd_io(slot->urb, u->pipe_in, qnx_rx_urb_cb, slot, USBD_TIME_INFINITY);
    if (rc != EOK) {
        slot->in_flight = false;
        u->rx_inflight--;
        return ICCOA_ERR_IO;
    }
    return ICCOA_OK;
}

static void qnx_rx_urb_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl) {
    qnx_urb_slot_t *slot = (qnx_urb_slot_t *)hdl;
    if (!slot || !slot->owner) {
        return;
    }
    struct iccoa_usb_aoa *u = slot->owner;

    uint32_t st = 0;
    uint32_t xlen = 0;
    int st_rc = usbd_urb_status(urb, &st, &xlen);

    iccoa_urb_class_t cls;
    iccoa_qnx_urb_classify(st_rc, st, xlen, slot->buf_size, &cls);

    if (cls.need_reset_pipe && pipe) {
        (void)usbd_reset_pipe(pipe);
    }

    bool log_stale = false;
    bool log_overflow = false;
    bool log_bp = false;
    uint64_t stale_total = 0;
    uint64_t bp_total = 0;
    size_t ring_used_snap = 0;

    aoa_mutex_lock(&u->lock);
    slot->in_flight = false;
    slot->parked    = false;
    if (u->rx_inflight > 0) {
        u->rx_inflight--;
    }

    if (cls.need_reset_pipe) {
        u->stats.rx_stalls_reset++;
    }
    if (cls.accept_data) {
        u->stats.rx_urbs_completed++;
        u->stats.rx_bytes += xlen;
        bool overflowed = false;
        (void)iccoa_usb_rx_ring_push(&u->rx_ring, slot->dma_buf, xlen, &overflowed);
        if (overflowed) {
            u->stats.rx_ring_overflows++;
            u->stats.rx_errors++;
            ring_used_snap = u->rx_ring.used;
            log_overflow = true;
            cls.fatal = true; /* Force clean resync; NEVER silently drop bytes mid-frame! */
        } else {
            aoa_cond_signal(&u->rx_cond);
        }
    } else {
        if (!cls.is_cmp && !cls.is_aborted && xlen > 0u) {
            u->stats.rx_stale_xlen_dropped++;
            stale_total = u->stats.rx_stale_xlen_dropped;
            uint64_t now = iccoa_monotonic_ms();
            if (stale_total <= 4u ||
                (now >= u->last_stale_log_ms && (now - u->last_stale_log_ms) >= 5000u)) {
                u->last_stale_log_ms = now;
                log_stale = true;
            }
        }
        if (!cls.is_cmp && !cls.is_timeout && !cls.is_aborted && !cls.need_reset_pipe) {
            u->stats.rx_errors++;
        }
    }

    if (cls.fatal || !u->attached || u->closing) {
        if (cls.is_noanswer) {
            u->unplugged = true;
        }
        if (cls.fatal && u->attached) {
            u->attached = false;
            u->stats.connected = false;
            u->detach_pending = true;
            aoa_cond_broadcast(&u->rx_cond);
            aoa_cond_broadcast(&u->tx_cond);
            aoa_cond_broadcast(&u->conn_cond);
            aoa_cond_broadcast(&u->probe_cond);
        }
        if (u->rx_inflight == 0) {
            aoa_cond_broadcast(&u->drain_cond);
        }
    } else if (iccoa_usb_rx_ring_should_pause(&u->rx_ring)) {
        /* v1.5 P1 USB NAK backpressure: park this RX URB slot until consumer frees ring space.
         * Parked slots are NOT in-flight (never counted in rx_inflight -> zero detach deadlock). */
        slot->parked = true;
        u->rx_parked_count++;
        u->rx_ring.backpressure_pauses++;
        u->stats.rx_backpressure_pauses++;
        bp_total = u->stats.rx_backpressure_pauses;
        ring_used_snap = u->rx_ring.used;
        if (bp_total <= 4u || (bp_total % 64u) == 0u) {
            log_bp = true;
        }
        if (u->rx_inflight == 0) {
            aoa_cond_broadcast(&u->drain_cond);
        }
    } else {
        if (qnx_submit_rx_slot_locked(u, slot) != ICCOA_OK && u->rx_inflight == 0) {
            aoa_cond_broadcast(&u->drain_cond);
        }
    }
    aoa_mutex_unlock(&u->lock);

    if (log_overflow) {
        ICCOA_LOGE(TAG, "USB RX ring overflow (used=%u/%u xlen=%u) -> forcing clean detach to prevent mux desync",
                   (unsigned)ring_used_snap, (unsigned)ICCOA_USB_RX_RING_CAP, (unsigned)xlen);
    }
    if (log_bp) {
        ICCOA_LOGW(TAG, "USB RX backpressure active: parked slot=%u (ring_used=%u/%u total_pauses=%llu)",
                   (unsigned)slot->slot_idx, (unsigned)ring_used_snap,
                   (unsigned)ICCOA_USB_RX_RING_CAP, (unsigned long long)bp_total);
    }
    if (log_stale) {
        ICCOA_LOGW(TAG, "Blocked dirty io-usb slab xlen=%u on non-CMP RX URB (slot=%u st_rc=%d st=0x%08x total=%llu)",
                   (unsigned)xlen, (unsigned)slot->slot_idx, st_rc, (unsigned)st,
                   (unsigned long long)stale_total);
    } else if (cls.is_aborted) {
        ICCOA_LOGD(TAG, "RX URB slot=%u aborted cleanly (st_rc=%d st=0x%08x)",
                   (unsigned)slot->slot_idx, st_rc, (unsigned)st);
    }
}

static void qnx_tx_urb_cb(struct usbd_urb *urb, struct usbd_pipe *pipe, void *hdl) {
    qnx_urb_slot_t *slot = (qnx_urb_slot_t *)hdl;
    if (!slot || !slot->owner) {
        return;
    }
    struct iccoa_usb_aoa *u = slot->owner;

    uint32_t st = 0;
    uint32_t xlen = 0;
    int st_rc = usbd_urb_status(urb, &st, &xlen);

    if ((st & USBD_USB_STATUS_MASK) == USBD_STATUS_STALL && pipe) {
        (void)usbd_reset_pipe(pipe);
    }

    aoa_mutex_lock(&u->lock);
    slot->st_rc     = st_rc;
    slot->status    = st;
    slot->xfer_len  = xlen;
    slot->in_flight = false;
    slot->done      = true;
    if (u->tx_inflight > 0) {
        u->tx_inflight--;
    }
    if ((st & USBD_USB_STATUS_MASK) == USBD_STATUS_STALL) {
        u->stats.tx_stalls_reset++;
    }
    aoa_cond_broadcast(&u->tx_cond);
    if (u->tx_inflight == 0) {
        aoa_cond_broadcast(&u->drain_cond);
    }
    aoa_mutex_unlock(&u->lock);
}

/* Strict /eso/bin/apps/gal teardown order with atomic ownership claim (zero double-free/UAF):
 * usbd_abort_pipe -> wait drain -> usbd_close_pipe -> usbd_free_urb/usbd_free -> usbd_detach.
 * MUST ONLY be called from non-eventloop threads (aoa_probe_thread / main close_session / stop),
 * NEVER from libusbdi eventloop callbacks (qnx_cb_removal / qnx_cb_insertion)! */
static void qnx_detach_active_aoa(struct iccoa_usb_aoa *u) {
    aoa_mutex_lock(&u->lock);
    /* P1 FIX (v1.2): If another non-eventloop thread is already tearing down (u->closing),
     * WAIT on drain_cond until teardown finishes so iccoa_usb_aoa_stop() never races into
     * usbd_disconnect() while pipes/URBs/dev are still being closed/freed! */
    while (u->closing) {
        (void)aoa_cond_timedwait(&u->drain_cond, &u->lock, 100u);
    }
    if (!u->dev && !u->pipe_in && !u->pipe_out) {
        u->detach_pending = false;
        aoa_mutex_unlock(&u->lock);
        return;
    }
    u->closing         = true;
    u->detach_pending  = false;
    u->attached        = false;
    /* v1.9.0 P1-A4 FIX: Do NOT clear u->unplugged here! qnx_cb_removal() sets u->unplugged=true
     * before probe_thread tears down the device; preserving u->unplugged until the next clean
     * qnx_try_attach_aoa_device() ensures mux_read_exact reports USB_UNPLUGGED (not IO_ERROR). */
    u->stats.connected = false;
    for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
        u->rx_slots[i].parked = false;
    }
    u->rx_parked_count = 0u;
    struct usbd_pipe   *pin  = u->pipe_in;
    struct usbd_pipe   *pout = u->pipe_out;
    struct usbd_device *dev  = u->dev;
    aoa_cond_broadcast(&u->rx_cond);
    aoa_cond_broadcast(&u->tx_cond);
    aoa_cond_broadcast(&u->conn_cond);
    aoa_mutex_unlock(&u->lock);

    if (pin)  (void)usbd_abort_pipe(pin);
    if (pout) (void)usbd_abort_pipe(pout);

    aoa_mutex_lock(&u->lock);
    uint64_t deadline = iccoa_monotonic_ms() + 2000u;
    while ((u->rx_inflight > 0 || u->tx_inflight > 0 || u->reset_inflight > 0) &&
           iccoa_monotonic_ms() < deadline) {
        (void)aoa_cond_timedwait(&u->drain_cond, &u->lock, 100u);
    }
    u->pipe_in  = NULL;
    u->pipe_out = NULL;
    u->dev      = NULL;
    aoa_mutex_unlock(&u->lock);

    if (pin)  (void)usbd_close_pipe(pin);
    if (pout) (void)usbd_close_pipe(pout);

    for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
        if (u->rx_slots[i].urb) {
            usbd_free_urb(u->rx_slots[i].urb);
            u->rx_slots[i].urb = NULL;
        }
        if (u->rx_slots[i].dma_buf) {
            usbd_free(u->rx_slots[i].dma_buf);
            u->rx_slots[i].dma_buf = NULL;
        }
        u->rx_slots[i].in_flight = false;
        u->rx_slots[i].parked    = false;
    }
    for (uint32_t i = 0; i < ICCOA_USB_TX_URB_COUNT; i++) {
        if (u->tx_slots[i].urb) {
            usbd_free_urb(u->tx_slots[i].urb);
            u->tx_slots[i].urb = NULL;
        }
        if (u->tx_slots[i].dma_buf) {
            usbd_free(u->tx_slots[i].dma_buf);
            u->tx_slots[i].dma_buf = NULL;
        }
        u->tx_slots[i].in_flight = false;
        u->tx_slots[i].parked    = false;
        u->tx_slots[i].done      = false;
    }

    if (dev) {
        (void)usbd_detach(dev);
    }

    aoa_mutex_lock(&u->lock);
    iccoa_usb_rx_ring_reset(&u->rx_ring);
    u->rx_parked_count = 0u;
    u->closing = false;
    aoa_cond_broadcast(&u->drain_cond);
    aoa_cond_broadcast(&u->conn_cond);
    aoa_cond_broadcast(&u->probe_cond);
    aoa_mutex_unlock(&u->lock);
    ICCOA_LOGI(TAG, "Active AOA device detached cleanly");
}

static void qnx_try_attach_aoa_device(struct iccoa_usb_aoa *u,
                                      struct usbd_connection *conn,
                                      usbd_device_instance_t *inst) {
    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;

    /* STRICT: on 0x18D1:0x2D01 (AOA+ADB), io-usb notifies each interface separately.
     * ONLY claim bInterfaceClass=0xFF / SubClass=0xFF / Protocol=0x00 (Interface 0)! */
    if (inst->ident.dclass != USBD_CONNECT_WILDCARD &&
        inst->ident.dclass != 0u &&
        !iccoa_usb_is_aoa_data_interface((uint8_t)inst->ident.dclass,
                                         (uint8_t)inst->ident.subclass,
                                         (uint8_t)inst->ident.protocol)) {
        ICCOA_LOGD(TAG, "Ignoring non-AOA interface %u (cls=0x%02x/sub=0x%02x/proto=0x%02x) on %04x:%04x",
                   (unsigned)inst->iface,
                   (unsigned)inst->ident.dclass,
                   (unsigned)inst->ident.subclass,
                   (unsigned)inst->ident.protocol, vid, pid);
        return;
    }

    aoa_mutex_lock(&u->lock);
    bool already = (u->stopping || u->attached || u->dev != NULL || u->closing || u->detach_pending);
    aoa_mutex_unlock(&u->lock);
    if (already) {
        return;
    }

    struct usbd_device *dev = NULL;
    errno = 0;
    int arc = usbd_attach(conn, inst, 0, &dev);
    if (arc != EOK || !dev) {
        ICCOA_LOGW(TAG, "AOA attach %04x:%04x iface=%u failed: rc=%d errno=%d",
                   vid, pid, (unsigned)inst->iface, arc, errno);
        return;
    }

    struct usbd_desc_node *cfg_node = NULL;
    uint8_t cfg_val = (uint8_t)(inst->config ? inst->config : 1u);
    usbd_configuration_descriptor_t *cdesc = usbd_configuration_descriptor(dev, cfg_val, &cfg_node);
    if (!cdesc || !cfg_node) {
        (void)usbd_detach(dev);
        return;
    }

    /* Locate exact AOA Bulk interface (0xFF/0xFF/0x00), scanning past altsettings up to 64 */
    struct usbd_desc_node *aoa_iface_node = NULL;
    usbd_interface_descriptor_t *aoa_idesc = NULL;
    for (int i = 0; i < 64; i++) {
        struct usbd_desc_node *in = NULL;
        usbd_descriptors_t *d = usbd_parse_descriptors(dev, cfg_node, USB_DESC_INTERFACE, i, &in);
        if (!d) break;
        if (d->interface.bInterfaceNumber == inst->iface &&
            iccoa_usb_is_aoa_data_interface(d->interface.bInterfaceClass,
                                            d->interface.bInterfaceSubClass,
                                            d->interface.bInterfaceProtocol)) {
            aoa_idesc = &d->interface;
            aoa_iface_node = in;
            break;
        }
    }

    if (!aoa_idesc || !aoa_iface_node) {
        ICCOA_LOGW(TAG, "No 0xFF/0xFF/0x00 AOA interface found on %04x:%04x", vid, pid);
        (void)usbd_detach(dev);
        return;
    }

    usbd_descriptors_t *ep_in_desc = NULL;
    usbd_descriptors_t *ep_out_desc = NULL;
    for (int e = 0; e < 32; e++) {
        struct usbd_desc_node *en = NULL;
        usbd_descriptors_t *ed = usbd_parse_descriptors(dev, aoa_iface_node, USB_DESC_ENDPOINT, e, &en);
        if (!ed) break;
        if ((ed->endpoint.bmAttributes & 0x03u) == USB_ATTRIB_BULK) {
            if (ed->endpoint.bEndpointAddress & USB_ENDPOINT_IN) {
                if (!ep_in_desc) ep_in_desc = ed;
            } else {
                if (!ep_out_desc) ep_out_desc = ed;
            }
        }
    }

    if (!ep_in_desc || !ep_out_desc) {
        ICCOA_LOGE(TAG, "AOA interface %u on %04x:%04x missing Bulk IN/OUT endpoints",
                   (unsigned)aoa_idesc->bInterfaceNumber, vid, pid);
        (void)usbd_detach(dev);
        return;
    }

    struct usbd_pipe *pin = NULL;
    struct usbd_pipe *pout = NULL;
    if (usbd_open_pipe(dev, ep_in_desc, &pin) != EOK ||
        usbd_open_pipe(dev, ep_out_desc, &pout) != EOK) {
        ICCOA_LOGE(TAG, "usbd_open_pipe failed on %04x:%04x", vid, pid);
        if (pin)  (void)usbd_close_pipe(pin);
        if (pout) (void)usbd_close_pipe(pout);
        (void)usbd_detach(dev);
        return;
    }

    aoa_mutex_lock(&u->lock);
    if (u->stopping || u->attached || u->dev != NULL || u->closing || u->detach_pending) {
        aoa_mutex_unlock(&u->lock);
        (void)usbd_close_pipe(pin);
        (void)usbd_close_pipe(pout);
        (void)usbd_detach(dev);
        return;
    }
    u->dev              = dev;
    u->dev_inst         = *inst;
    u->pipe_in          = pin;
    u->pipe_out         = pout;
    iccoa_usb_rx_ring_reset(&u->rx_ring);
    u->rx_inflight      = 0;
    u->rx_parked_count  = 0;
    u->tx_inflight      = 0;
    u->closing          = false;
    u->detach_pending   = false;
    u->attached         = true;
    u->unplugged        = false;
    u->stats.connected  = true;
    u->stats.active_vid = vid;
    u->stats.active_pid = pid;
    u->stats.active_iface = aoa_idesc->bInterfaceNumber;
    u->stats.ep_in      = ep_in_desc->endpoint.bEndpointAddress;
    u->stats.ep_out     = ep_out_desc->endpoint.bEndpointAddress;

    bool alloc_ok = true;
    for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
        u->rx_slots[i].owner     = u;
        u->rx_slots[i].slot_idx  = i;
        u->rx_slots[i].buf_size  = ICCOA_USB_RX_URB_SIZE;
        u->rx_slots[i].in_flight = false;
        u->rx_slots[i].parked    = false;
        u->rx_slots[i].urb       = usbd_alloc_urb(NULL);
        u->rx_slots[i].dma_buf   = (uint8_t *)usbd_alloc(ICCOA_USB_RX_URB_SIZE);
        if (!u->rx_slots[i].urb || !u->rx_slots[i].dma_buf) {
            alloc_ok = false;
        }
    }
    for (uint32_t i = 0; i < ICCOA_USB_TX_URB_COUNT; i++) {
        u->tx_slots[i].owner     = u;
        u->tx_slots[i].slot_idx  = i;
        u->tx_slots[i].buf_size  = ICCOA_USB_TX_URB_SIZE;
        u->tx_slots[i].in_flight = false;
        u->tx_slots[i].parked    = false;
        u->tx_slots[i].done      = false;
        u->tx_slots[i].urb       = usbd_alloc_urb(NULL);
        u->tx_slots[i].dma_buf   = (uint8_t *)usbd_alloc(ICCOA_USB_TX_URB_SIZE);
        if (!u->tx_slots[i].urb || !u->tx_slots[i].dma_buf) {
            alloc_ok = false;
        }
    }

    if (!alloc_ok) {
        /* P0-A FIX (v1.2): Running on libusbdi eventloop with zero submitted URBs ->
         * free locally (NEVER call qnx_detach_active_aoa() from eventloop!). */
        for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
            if (u->rx_slots[i].urb) {
                usbd_free_urb(u->rx_slots[i].urb);
                u->rx_slots[i].urb = NULL;
            }
            if (u->rx_slots[i].dma_buf) {
                usbd_free(u->rx_slots[i].dma_buf);
                u->rx_slots[i].dma_buf = NULL;
            }
            u->rx_slots[i].in_flight = false;
        }
        for (uint32_t i = 0; i < ICCOA_USB_TX_URB_COUNT; i++) {
            if (u->tx_slots[i].urb) {
                usbd_free_urb(u->tx_slots[i].urb);
                u->tx_slots[i].urb = NULL;
            }
            if (u->tx_slots[i].dma_buf) {
                usbd_free(u->tx_slots[i].dma_buf);
                u->tx_slots[i].dma_buf = NULL;
            }
            u->tx_slots[i].in_flight = false;
            u->tx_slots[i].done      = false;
        }
        u->dev             = NULL;
        u->pipe_in         = NULL;
        u->pipe_out        = NULL;
        u->attached        = false;
        u->unplugged       = true;
        u->stats.connected = false;
        u->closing         = false;
        u->detach_pending  = false;
        aoa_mutex_unlock(&u->lock);
        ICCOA_LOGE(TAG, "usbd_alloc DMA pool allocation failed -> local cleanup");
        (void)usbd_close_pipe(pin);
        (void)usbd_close_pipe(pout);
        (void)usbd_detach(dev);
        return;
    }

    /* Prime 4 x 16 KiB async RX URBs (USBD_TIME_INFINITY, OEM gal aligned) */
    uint32_t primed = 0;
    for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
        if (qnx_submit_rx_slot_locked(u, &u->rx_slots[i]) == ICCOA_OK) {
            primed++;
        }
    }
    uint32_t cancelled_probes = iccoa_aoa_probe_schedule_cancel_all(&u->probe_sched);
    iccoa_aoa_2d00_debounce_cancel_all(&u->aoa_2d00_db);
    if (cancelled_probes > 0u) {
        aoa_cond_broadcast(&u->probe_cond);
    }
    aoa_cond_broadcast(&u->conn_cond);
    aoa_mutex_unlock(&u->lock);

    ICCOA_LOGI(TAG, "Attached AOA %04x:%04x iface=%u (0xFF/0xFF/0x00) EP_IN=0x%02x EP_OUT=0x%02x RX_URBs=%u/%u (cancelled_probes=%u)",
               vid, pid, (unsigned)aoa_idesc->bInterfaceNumber,
               (unsigned)ep_in_desc->endpoint.bEndpointAddress,
               (unsigned)ep_out_desc->endpoint.bEndpointAddress,
               (unsigned)primed, (unsigned)ICCOA_USB_RX_URB_COUNT,
               (unsigned)cancelled_probes);
}

static void qnx_cb_insertion(struct usbd_connection *conn, usbd_device_instance_t *inst) {
    struct iccoa_usb_aoa *u = g_qnx_usb_inst;
    if (!u || !inst) {
        return;
    }
    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;

    /* P0-3 (v1.2): Pure passive ZERO-INTRUSION tracking of Apple (0x05AC) devices.
     * STRICTLY NEVER call usbd_attach() or send any control packet to 0x05AC! */
    if (vid == ICCOA_USB_VID_APPLE) {
        bool added = false;
        bool presence_changed = false;
        bool now_present = false;
        uint32_t count = 0;
        iccoa_usb_apple_cb_t cb = NULL;
        void *cb_user = NULL;

        aoa_mutex_lock(&u->lock);
        if (!u->stopping) {
            added = iccoa_apple_usb_tracker_on_insert(&u->apple_tracker,
                                                      inst->path, inst->devno, inst->generation,
                                                      pid, &presence_changed);
            now_present = iccoa_apple_usb_tracker_has_any(&u->apple_tracker);
            count = u->apple_tracker.count;
            if (presence_changed) {
                cb = u->on_apple_usb_change;
                cb_user = u->apple_cb_user;
            }
        }
        aoa_mutex_unlock(&u->lock);

        if (added) {
            ICCOA_LOGI(TAG, "Apple USB device inserted (%04x:%04x path=%u devno=%u gen=%u, active_apple=%u) [passive zero-intrusion]",
                       vid, pid, (unsigned)inst->path, (unsigned)inst->devno,
                       (unsigned)inst->generation, (unsigned)count);
        }
        if (cb) {
            cb(cb_user, now_present);
        }
        return;
    }

    /* v1.9.3 / v2.0.0 P0 FIX: Strictly ignore Huawei (0x12D1), Honor HiCar (0x339B), and
     * Realtek Bluetooth dongle (0x0BDA, owned by iccoa_ble_hci) at Apple-grade zero-intrusion
     * level (NEVER usbd_attach, NEVER send AOA 51/52/53!) */
    if (iccoa_usb_is_strictly_ignored_vid(vid)) {
        if (inst->iface == 0u) {
            ICCOA_LOGI(TAG, "Ignoring %s USB device %04x:%04x (path=%u devno=%u gen=%u) [zero-intrusion coexist]",
                       (vid == ICCOA_USB_VID_REALTEK_BT) ? "Realtek BT" : "HiCar",
                       vid, pid, (unsigned)inst->path, (unsigned)inst->devno,
                       (unsigned)inst->generation);
        }
        return;
    }

    bool is_aoa   = iccoa_usb_is_aoa_device(vid, pid);
    bool is_phone = iccoa_usb_is_supported_phone_vid(vid);

    if (!is_aoa && !is_phone) {
        return;
    }

    ICCOA_LOGI(TAG, "USB INSERT %04x:%04x path=%u devno=%u gen=%u cfg=%u iface=%u alt=%u cls=0x%02x/sub=0x%02x/proto=0x%02x",
               vid, pid,
               (unsigned)inst->path, (unsigned)inst->devno, (unsigned)inst->generation,
               (unsigned)inst->config, (unsigned)inst->iface, (unsigned)inst->alternate,
               (unsigned)inst->ident.dclass, (unsigned)inst->ident.subclass,
               (unsigned)inst->ident.protocol);

    aoa_mutex_lock(&u->lock);
    bool stopping = u->stopping;
    if (!u->conn && conn) {
        u->conn = conn;
    }
    aoa_mutex_unlock(&u->lock);
    if (stopping) {
        return;
    }

    if (is_aoa) {
        /* Ignore non-AOA interfaces (e.g. ADB MI_01 0xFF/0x42/0x01) before debounce/attach */
        if (inst->ident.dclass != USBD_CONNECT_WILDCARD &&
            inst->ident.dclass != 0u &&
            !iccoa_usb_is_aoa_data_interface((uint8_t)inst->ident.dclass,
                                             (uint8_t)inst->ident.subclass,
                                             (uint8_t)inst->ident.protocol)) {
            return;
        }
        if (iccoa_aoa_2d00_debounce_needs_delay(vid, pid)) {
            iccoa_aoa_probe_dev_id_t dev_id;
            qnx_dev_id_from_inst(inst, &dev_id);
            bool armed = false;
            aoa_mutex_lock(&u->lock);
            if (!u->stopping && !u->attached && u->dev == NULL && !u->closing && !u->detach_pending) {
                iccoa_aoa_2d00_debounce_arm(&u->aoa_2d00_db, &dev_id, iccoa_monotonic_ms());
                aoa_cond_signal(&u->probe_cond);
                armed = true;
            }
            aoa_mutex_unlock(&u->lock);
            if (armed) {
                ICCOA_LOGI(TAG, "Debouncing transient 18d1:2d00 (path=%u devno=%u gen=%u iface=%u) for %ums before attach",
                           (unsigned)inst->path, (unsigned)inst->devno,
                           (unsigned)inst->generation, (unsigned)inst->iface,
                           (unsigned)ICCOA_AOA_2D00_DEBOUNCE_MS);
            }
        } else {
            /* 18d1:2d01 / 2d04 / 2d05: 0ms immediate attach (cancel any stale 2d00 debounce) */
            aoa_mutex_lock(&u->lock);
            iccoa_aoa_2d00_debounce_cancel_all(&u->aoa_2d00_db);
            aoa_mutex_unlock(&u->lock);
            qnx_try_attach_aoa_device(u, conn, inst);
        }
    } else {
        qnx_enqueue_phone_probe(u, conn, inst);
    }
}

static void qnx_cb_removal(struct usbd_connection *conn, usbd_device_instance_t *inst) {
    (void)conn;
    struct iccoa_usb_aoa *u = g_qnx_usb_inst;
    if (!u || !inst) {
        return;
    }
    uint16_t vid = (uint16_t)inst->ident.vendor;
    uint16_t pid = (uint16_t)inst->ident.device;
    if (iccoa_usb_is_aoa_device(vid, pid) || iccoa_usb_is_supported_phone_vid(vid)) {
        ICCOA_LOGI(TAG, "USB REMOVE %04x:%04x path=%u devno=%u gen=%u iface=%u",
                   vid, pid,
                   (unsigned)inst->path, (unsigned)inst->devno,
                   (unsigned)inst->generation, (unsigned)inst->iface);
    }

    bool apple_removed = false;
    bool apple_presence_changed = false;
    bool apple_now_present = false;
    uint16_t removed_apple_pid = 0;
    uint32_t apple_count = 0;
    iccoa_usb_apple_cb_t apple_cb = NULL;
    void *apple_cb_user = NULL;

    aoa_mutex_lock(&u->lock);
    /* P0-3 (v1.2): match Apple device removal strictly by (path, devno, generation),
     * independent of removal callback inst->ident.vendor! */
    apple_removed = iccoa_apple_usb_tracker_on_remove(&u->apple_tracker,
                                                      inst->path, inst->devno, inst->generation,
                                                      &removed_apple_pid, &apple_presence_changed);
    apple_now_present = iccoa_apple_usb_tracker_has_any(&u->apple_tracker);
    apple_count = u->apple_tracker.count;
    if (apple_presence_changed) {
        apple_cb = u->on_apple_usb_change;
        apple_cb_user = u->apple_cb_user;
    }

    bool cancelled_probe = iccoa_aoa_probe_schedule_cancel_device(
        &u->probe_sched, inst->path, inst->devno, inst->generation);
    bool dropped_2d00 = iccoa_aoa_2d00_debounce_on_remove(
        &u->aoa_2d00_db, inst->path, inst->devno, inst->generation);
    uint64_t total_2d00_drops = 0u;
    if (dropped_2d00) {
        u->stats.aoa_2d00_debounced_drops++;
        total_2d00_drops = u->stats.aoa_2d00_debounced_drops;
    }
    if (cancelled_probe || dropped_2d00) {
        aoa_cond_broadcast(&u->probe_cond);
    }
    /* P0-2 FIX: match against u->dev != NULL (not u->attached, which RX callback may clear first!) */
    bool match = (u->dev != NULL) &&
                 u->dev_inst.path == inst->path &&
                 u->dev_inst.devno == inst->devno &&
                 u->dev_inst.generation == inst->generation;
    if (match) {
        /* P0-A FIX (v1.2): NEVER call qnx_detach_active_aoa() synchronously on single-threaded
         * libusbdi eventloop (would self-deadlock 2000ms waiting on drain_cond & cause URB UAF!).
         * Mark disconnected + detach_pending and wake non-eventloop threads to perform teardown. */
        u->attached        = false;
        u->unplugged       = true;
        u->stats.connected = false;
        u->detach_pending  = true;
        aoa_cond_broadcast(&u->rx_cond);
        aoa_cond_broadcast(&u->tx_cond);
        aoa_cond_broadcast(&u->conn_cond);
        aoa_cond_broadcast(&u->probe_cond);
    }
    aoa_mutex_unlock(&u->lock);

    if (apple_removed) {
        ICCOA_LOGI(TAG, "Apple USB device removed (05ac:%04x path=%u devno=%u gen=%u, active_apple=%u)",
                   removed_apple_pid, (unsigned)inst->path, (unsigned)inst->devno,
                   (unsigned)inst->generation, (unsigned)apple_count);
    }
    if (apple_cb) {
        apple_cb(apple_cb_user, apple_now_present);
    }

    if (cancelled_probe) {
        ICCOA_LOGI(TAG, "Cancelled pending AOA probe for removed %04x:%04x (path=%u devno=%u gen=%u)",
                   vid, pid, (unsigned)inst->path, (unsigned)inst->devno, (unsigned)inst->generation);
    }
    if (dropped_2d00) {
        ICCOA_LOGI(TAG, "Filtered transient 18d1:2d00 glitch removed within <%ums (path=%u devno=%u gen=%u drops=%llu)",
                   (unsigned)ICCOA_AOA_2D00_DEBOUNCE_MS,
                   (unsigned)inst->path, (unsigned)inst->devno, (unsigned)inst->generation,
                   (unsigned long long)total_2d00_drops);
    }

    if (match) {
        ICCOA_LOGI(TAG, "AOA device %04x:%04x removed (devno=%u) -> scheduled async non-eventloop detach",
                   (unsigned)inst->ident.vendor, (unsigned)inst->ident.device,
                   (unsigned)inst->devno);
    }
}

static int qnx_transport_read_bulk(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)impl;
    if (!u || !buf || max_len == 0) {
        return ICCOA_ERR_INVAL;
    }
    aoa_mutex_lock(&u->lock);
    uint64_t deadline = iccoa_monotonic_ms() + timeout_ms;
    while (u->rx_ring.used == 0u && u->attached && !u->closing) {
        uint64_t now = iccoa_monotonic_ms();
        if (now >= deadline) {
            break;
        }
        uint32_t rem = (uint32_t)(deadline - now);
        (void)aoa_cond_timedwait(&u->rx_cond, &u->lock, rem);
    }
    if (u->rx_ring.used == 0u) {
        int rc = (!u->attached || u->closing)
               ? (u->unplugged ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_IO)
               : 0;
        aoa_mutex_unlock(&u->lock);
        return rc;
    }
    size_t take = iccoa_usb_rx_ring_pop(&u->rx_ring, buf, max_len);

    /* v1.5 P1 backpressure resume: re-arm any parked RX URB slots once ring free space recovers */
    if (u->rx_parked_count > 0u && u->attached && !u->closing && u->pipe_in &&
        !iccoa_usb_rx_ring_should_pause(&u->rx_ring)) {
        for (uint32_t i = 0; i < ICCOA_USB_RX_URB_COUNT; i++) {
            qnx_urb_slot_t *slot = &u->rx_slots[i];
            if (slot->parked && !slot->in_flight) {
                slot->parked = false;
                if (u->rx_parked_count > 0u) {
                    u->rx_parked_count--;
                }
                if (qnx_submit_rx_slot_locked(u, slot) == ICCOA_OK) {
                    u->rx_ring.backpressure_resumes++;
                    u->stats.rx_backpressure_resumes++;
                }
            }
        }
    }

    aoa_mutex_unlock(&u->lock);
    return (int)take;
}

static int qnx_transport_write_bulk(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)impl;
    if (!u || (!data && len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    if (len == 0) {
        return ICCOA_OK;
    }
    uint32_t eff_timeout = (timeout_ms > 0) ? timeout_ms : ICCOA_USB_TX_TIMEOUT_MS;

    size_t offset = 0;
    while (offset < len) {
        /* Submit up to 4 concurrent DMA TX URBs in-order for this transfer */
        uint32_t batch = 0;
        uint32_t batch_idx[ICCOA_USB_TX_URB_COUNT];
        size_t   batch_lens[ICCOA_USB_TX_URB_COUNT];

        aoa_mutex_lock(&u->lock);
        if (!u->attached || u->closing || !u->pipe_out) {
            int rc_unp = u->unplugged ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_IO;
            aoa_mutex_unlock(&u->lock);
            return rc_unp;
        }

        /* P1-1 FIX: Wait for any lingering in-flight TX slots before submitting next batch
         * (prevents 100% CPU livelock when batch == 0 after a prior timeout!). */
        uint64_t wait_dl = iccoa_monotonic_ms() + eff_timeout;
        while (u->tx_inflight >= ICCOA_USB_TX_URB_COUNT && u->attached && !u->closing) {
            uint64_t now = iccoa_monotonic_ms();
            if (now >= wait_dl) {
                break;
            }
            (void)aoa_cond_timedwait(&u->tx_cond, &u->lock, (uint32_t)(wait_dl - now));
        }
        if (!u->attached || u->closing || !u->pipe_out) {
            int rc_unp = u->unplugged ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_IO;
            aoa_mutex_unlock(&u->lock);
            return rc_unp;
        }

        int submit_err = ICCOA_OK;
        for (uint32_t sidx = 0; sidx < ICCOA_USB_TX_URB_COUNT && offset < len; sidx++) {
            qnx_urb_slot_t *slot = &u->tx_slots[sidx];
            if (slot->in_flight) {
                continue;
            }
            size_t chunk = ICCOA_MIN(len - offset, slot->buf_size);
            memcpy(slot->dma_buf, data + offset, chunk);
            slot->done     = false;
            slot->st_rc    = 0;
            slot->status   = 0;
            slot->xfer_len = 0;

            int rc = usbd_setup_bulk(slot->urb, URB_DIR_OUT | URB_SHORT_XFER_OK,
                                     slot->dma_buf, (uint32_t)chunk);
            if (rc != EOK) {
                u->stats.tx_errors++;
                submit_err = ICCOA_ERR_IO;
                break;
            }
            slot->in_flight = true;
            u->tx_inflight++;
            rc = usbd_io(slot->urb, u->pipe_out, qnx_tx_urb_cb, slot, eff_timeout);
            if (rc != EOK) {
                slot->in_flight = false;
                u->tx_inflight--;
                u->stats.tx_errors++;
                submit_err = ICCOA_ERR_IO;
                break;
            }
            batch_idx[batch]  = sidx;
            batch_lens[batch] = chunk;
            batch++;
            offset += chunk;
        }

        if (batch == 0) {
            aoa_mutex_unlock(&u->lock);
            return (submit_err != ICCOA_OK) ? submit_err : ICCOA_ERR_TIMEOUT;
        }

        /* Wait for ALL submitted slots in this batch even if a later slot failed to submit! */
        int batch_rc = submit_err;
        for (uint32_t i = 0; i < batch; i++) {
            qnx_urb_slot_t *slot = &u->tx_slots[batch_idx[i]];
            uint64_t deadline = iccoa_monotonic_ms() + eff_timeout + 500u;
            while (slot->in_flight && u->attached && !u->closing) {
                uint64_t now = iccoa_monotonic_ms();
                if (now >= deadline) {
                    break;
                }
                (void)aoa_cond_timedwait(&u->tx_cond, &u->lock, (uint32_t)(deadline - now));
            }
            if (slot->in_flight || !slot->done) {
                if (batch_rc == ICCOA_OK) batch_rc = ICCOA_ERR_TIMEOUT;
            } else {
                iccoa_urb_class_t cls;
                iccoa_qnx_urb_classify(slot->st_rc, slot->status, slot->xfer_len, slot->buf_size, &cls);
                if (!cls.is_cmp) {
                    u->stats.tx_errors++;
                    if (cls.is_noanswer) {
                        u->unplugged = true;
                    }
                    if (batch_rc == ICCOA_OK) {
                        batch_rc = cls.is_timeout
                                 ? ICCOA_ERR_TIMEOUT
                                 : (cls.is_noanswer ? ICCOA_ERR_USB_UNPLUGGED : ICCOA_ERR_IO);
                    }
                } else {
                    u->stats.tx_urbs_completed++;
                    u->stats.tx_bytes += batch_lens[i];
                }
            }
        }
        aoa_mutex_unlock(&u->lock);

        if (batch_rc != ICCOA_OK) {
            return batch_rc;
        }
    }
    return ICCOA_OK;
}

static int qnx_transport_reset_device(void *impl) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)impl;
    if (!u) {
        return ICCOA_ERR_INVAL;
    }
    /* P0-2 FIX: refcount reset_inflight so qnx_detach_active_aoa waits before usbd_detach(dev)! */
    aoa_mutex_lock(&u->lock);
    if (!u->dev || u->closing) {
        aoa_mutex_unlock(&u->lock);
        return ICCOA_ERR_NOT_FOUND;
    }
    struct usbd_device *dev = u->dev;
    u->reset_inflight++;
    aoa_mutex_unlock(&u->lock);

    ICCOA_LOGW(TAG, "Watchdog self-healing: issuing usbd_reset_device() to recover phone USB state");
    int rc = usbd_reset_device(dev);

    aoa_mutex_lock(&u->lock);
    u->stats.device_resets++;
    if (u->reset_inflight > 0) {
        u->reset_inflight--;
    }
    if (u->reset_inflight == 0) {
        aoa_cond_broadcast(&u->drain_cond);
    }
    aoa_mutex_unlock(&u->lock);

    qnx_detach_active_aoa(u);
    return (rc == EOK) ? ICCOA_OK : ICCOA_ERR_IO;
}

static bool qnx_transport_is_connected(void *impl) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)impl;
    if (!u) return false;
    aoa_mutex_lock(&u->lock);
    bool c = u->attached && !u->closing && !u->detach_pending;
    aoa_mutex_unlock(&u->lock);
    return c;
}

static void qnx_transport_close_session(void *impl) {
    struct iccoa_usb_aoa *u = (struct iccoa_usb_aoa *)impl;
    if (u) {
        qnx_detach_active_aoa(u);
    }
}

static const iccoa_transport_ops_t g_qnx_transport_ops = {
    .read_bulk     = qnx_transport_read_bulk,
    .write_bulk    = qnx_transport_write_bulk,
    .reset_device  = qnx_transport_reset_device,
    .is_connected  = qnx_transport_is_connected,
    .close_session = qnx_transport_close_session
};

iccoa_usb_aoa_t *iccoa_usb_aoa_create(const iccoa_config_t *cfg) {
    iccoa_usb_aoa_t *u = (iccoa_usb_aoa_t *)calloc(1, sizeof(*u));
    if (!u) {
        return NULL;
    }
    if (cfg) {
        u->cfg = *cfg;
    } else {
        iccoa_config_init_defaults(&u->cfg);
    }
    if (iccoa_usb_rx_ring_init(&u->rx_ring, QNX_RX_RING_CAP,
                               ICCOA_USB_RX_BACKPRESSURE_MIN_FREE) != ICCOA_OK) {
        free(u);
        return NULL;
    }
    aoa_mutex_init(&u->lock);
    aoa_cond_init(&u->conn_cond);
    aoa_cond_init(&u->rx_cond);
    aoa_cond_init(&u->tx_cond);
    aoa_cond_init(&u->drain_cond);
    aoa_cond_init(&u->probe_cond);
    iccoa_aoa_probe_schedule_init(&u->probe_sched,
                                  ICCOA_AOA_INITIAL_DELAY_MS,
                                  ICCOA_AOA_RETRY_INTERVAL_MS,
                                  ICCOA_AOA_MAX_ATTEMPTS);
    iccoa_aoa_2d00_debounce_init(&u->aoa_2d00_db, ICCOA_AOA_2D00_DEBOUNCE_MS);
    return u;
}

void iccoa_usb_aoa_destroy(iccoa_usb_aoa_t *usb) {
    if (!usb) return;
    iccoa_usb_aoa_stop(usb);
    aoa_cond_destroy(&usb->probe_cond);
    aoa_cond_destroy(&usb->drain_cond);
    aoa_cond_destroy(&usb->tx_cond);
    aoa_cond_destroy(&usb->rx_cond);
    aoa_cond_destroy(&usb->conn_cond);
    aoa_mutex_destroy(&usb->lock);
    iccoa_usb_rx_ring_free(&usb->rx_ring);
    free(usb);
}

int iccoa_usb_aoa_start(iccoa_usb_aoa_t *usb) {
    if (!usb) return ICCOA_ERR_INVAL;
    if (usb->running) return ICCOA_OK;

    static usbd_device_ident_t ident = {
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD,
        USBD_CONNECT_WILDCARD
    };
    static usbd_funcs_t funcs = {
        _USBDI_NFUNCS,
        qnx_cb_insertion,
        qnx_cb_removal,
        NULL
    };

    usbd_connect_parm_t parm;
    memset(&parm, 0, sizeof(parm));
    parm.path         = ICCOA_USB_STACK_PATH;
    parm.vusb         = USB_VERSION;
    parm.vusbd        = USBD_VERSION;
    parm.flags        = 0;
    parm.ident        = &ident;
    parm.funcs        = &funcs;
    parm.connect_wait = USBD_CONNECT_WAIT;
    parm.evtprio      = ICCOA_USB_WORKER_PRIO;

    aoa_mutex_lock(&usb->lock);
    usb->stopping       = false;
    usb->detach_pending = false;
    iccoa_apple_usb_tracker_init(&usb->apple_tracker);
    iccoa_aoa_probe_schedule_init(&usb->probe_sched,
                                  ICCOA_AOA_INITIAL_DELAY_MS,
                                  ICCOA_AOA_RETRY_INTERVAL_MS,
                                  ICCOA_AOA_MAX_ATTEMPTS);
    iccoa_aoa_2d00_debounce_init(&usb->aoa_2d00_db, ICCOA_AOA_2D00_DEBOUNCE_MS);
    aoa_mutex_unlock(&usb->lock);

    g_qnx_usb_inst = usb;
    int rc = usbd_connect(&parm, &usb->conn);
    if (rc != EOK || !usb->conn) {
        aoa_mutex_lock(&usb->lock);
        usb->stopping = true;
        aoa_mutex_unlock(&usb->lock);
        g_qnx_usb_inst = NULL;
        ICCOA_LOGE(TAG, "usbd_connect(%s) failed: rc=%d", ICCOA_USB_STACK_PATH, rc);
        return ICCOA_ERR_IO;
    }

    aoa_mutex_lock(&usb->lock);
    usb->running = true;
    aoa_mutex_unlock(&usb->lock);

    int trc = pthread_create(&usb->probe_thread, NULL, qnx_probe_thread_fn, usb);
    if (trc != 0) {
        ICCOA_LOGE(TAG, "pthread_create(aoa_probe_thread) failed: rc=%d", trc);
        aoa_mutex_lock(&usb->lock);
        usb->stopping = true;
        usb->running  = false;
        aoa_mutex_unlock(&usb->lock);
        (void)usbd_disconnect(usb->conn);
        usb->conn = NULL;
        g_qnx_usb_inst = NULL;
        return ICCOA_ERR_IO;
    }
    usb->probe_thread_started = true;

    ICCOA_LOGI(TAG, "Connected to QNX %s (AOA host active, delay=%ums hold=%ums retry=%umsx%u 2d00_db=%ums, RX=%ux%uB ring=%uKiB, TX=%ux%uB)",
               ICCOA_USB_STACK_PATH,
               (unsigned)ICCOA_AOA_INITIAL_DELAY_MS,
               (unsigned)ICCOA_AOA_HOLD_AFTER_START_MS,
               (unsigned)ICCOA_AOA_RETRY_INTERVAL_MS,
               (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
               (unsigned)ICCOA_AOA_2D00_DEBOUNCE_MS,
               (unsigned)ICCOA_USB_RX_URB_COUNT, (unsigned)ICCOA_USB_RX_URB_SIZE,
               (unsigned)(ICCOA_USB_RX_RING_CAP / 1024u),
               (unsigned)ICCOA_USB_TX_URB_COUNT, (unsigned)ICCOA_USB_TX_URB_SIZE);
    return ICCOA_OK;
}

void iccoa_usb_aoa_stop(iccoa_usb_aoa_t *usb) {
    if (!usb || (!usb->running && !usb->conn && !usb->probe_thread_started)) return;

    aoa_mutex_lock(&usb->lock);
    usb->stopping = true;
    usb->running  = false;
    iccoa_apple_usb_tracker_init(&usb->apple_tracker);
    (void)iccoa_aoa_probe_schedule_cancel_all(&usb->probe_sched);
    iccoa_aoa_2d00_debounce_cancel_all(&usb->aoa_2d00_db);
    aoa_cond_broadcast(&usb->probe_cond);
    aoa_cond_broadcast(&usb->conn_cond);
    aoa_cond_broadcast(&usb->rx_cond);
    aoa_cond_broadcast(&usb->tx_cond);
    aoa_mutex_unlock(&usb->lock);

    /* P1 FIX (v1.2): Join aoa_probe_thread FIRST, then qnx_detach_active_aoa (waits if
     * closing) while libusbdi eventloop is still alive to drain ABORTED URBs, and ONLY
     * THEN call usbd_disconnect()! */
    if (usb->probe_thread_started) {
        (void)pthread_join(usb->probe_thread, NULL);
        usb->probe_thread_started = false;
    }

    qnx_detach_active_aoa(usb);
    if (usb->conn) {
        (void)usbd_disconnect(usb->conn);
        usb->conn = NULL;
    }
    if (g_qnx_usb_inst == usb) {
        g_qnx_usb_inst = NULL;
    }
    aoa_mutex_lock(&usb->lock);
    aoa_cond_broadcast(&usb->conn_cond);
    aoa_mutex_unlock(&usb->lock);
}

int iccoa_usb_aoa_wait_connected(iccoa_usb_aoa_t *usb, uint32_t timeout_ms) {
    if (!usb) return ICCOA_ERR_INVAL;
    aoa_mutex_lock(&usb->lock);
    uint64_t deadline = iccoa_monotonic_ms() + timeout_ms;
    while (!usb->attached && usb->running) {
        uint64_t now = iccoa_monotonic_ms();
        if (timeout_ms > 0 && now >= deadline) {
            break;
        }
        uint32_t wait_ms = (timeout_ms == 0) ? 500u : (uint32_t)ICCOA_MIN(500u, deadline - now);
        (void)aoa_cond_timedwait(&usb->conn_cond, &usb->lock, wait_ms);
    }
    int rc = usb->attached ? ICCOA_OK : (usb->running ? ICCOA_ERR_TIMEOUT : ICCOA_ERR_IO);
    aoa_mutex_unlock(&usb->lock);
    return rc;
}

iccoa_transport_t iccoa_usb_aoa_as_transport(iccoa_usb_aoa_t *usb) {
    iccoa_transport_t t;
    t.ops  = &g_qnx_transport_ops;
    t.impl = usb;
    return t;
}

void iccoa_usb_aoa_set_apple_cb(iccoa_usb_aoa_t *usb, iccoa_usb_apple_cb_t cb, void *user) {
    if (!usb) return;
    aoa_mutex_lock(&usb->lock);
    usb->on_apple_usb_change = cb;
    usb->apple_cb_user       = user;
    aoa_mutex_unlock(&usb->lock);
}

bool iccoa_usb_aoa_has_apple_device(const iccoa_usb_aoa_t *usb) {
    if (!usb) return false;
    iccoa_usb_aoa_t *mu = (iccoa_usb_aoa_t *)usb;
    aoa_mutex_lock(&mu->lock);
    bool has = iccoa_apple_usb_tracker_has_any(&mu->apple_tracker);
    aoa_mutex_unlock(&mu->lock);
    return has;
}

void iccoa_usb_aoa_record_probed_vid(iccoa_usb_aoa_t *usb, uint16_t vid, uint64_t now_ms) {
    if (!usb || vid == 0u || vid == ICCOA_USB_VID_GOOGLE || iccoa_usb_is_strictly_ignored_vid(vid)) return;
    aoa_mutex_lock(&usb->lock);
    usb->last_probed_vid       = vid;
    usb->last_probed_vid_ms    = now_ms;
    usb->stats.last_probed_vid = vid;
    aoa_mutex_unlock(&usb->lock);
}

uint16_t iccoa_usb_aoa_get_last_probed_vid(const iccoa_usb_aoa_t *usb, uint64_t now_ms) {
    if (!usb) return 0u;
    iccoa_usb_aoa_t *mu = (iccoa_usb_aoa_t *)usb;
    aoa_mutex_lock(&mu->lock);
    uint16_t vid = 0u;
    if (mu->last_probed_vid != 0u && now_ms >= mu->last_probed_vid_ms &&
        (now_ms - mu->last_probed_vid_ms) <= (uint64_t)ICCOA_USB_PROBED_VID_TTL_MS) {
        vid = mu->last_probed_vid;
    }
    aoa_mutex_unlock(&mu->lock);
    return vid;
}

void iccoa_usb_aoa_get_stats(const iccoa_usb_aoa_t *usb, iccoa_usb_aoa_stats_t *out) {
    if (!usb || !out) return;
    iccoa_usb_aoa_t *mu = (iccoa_usb_aoa_t *)usb;
    aoa_mutex_lock(&mu->lock);
    *out = mu->stats;
    out->apple_usb_count = mu->apple_tracker.count;
    uint64_t now = iccoa_monotonic_ms();
    out->pending_probes = iccoa_aoa_probe_schedule_pending_count(&mu->probe_sched);
    uint32_t next_wait = 0u;
    if (iccoa_aoa_probe_schedule_next_wait_ms(&mu->probe_sched, now, &next_wait)) {
        out->next_probe_wait_ms = next_wait;
    } else {
        out->next_probe_wait_ms = 0u;
    }
    out->pending_vid         = 0u;
    out->pending_pid         = 0u;
    out->pending_attempt_num = 0u;
    for (size_t i = 0; i < ICCOA_AOA_PROBE_MAX_SLOTS; i++) {
        if (mu->probe_sched.slots[i].active) {
            out->pending_vid         = mu->probe_sched.slots[i].vid;
            out->pending_pid         = mu->probe_sched.slots[i].pid;
            out->pending_attempt_num = mu->probe_sched.slots[i].attempts;
            break;
        }
    }
    aoa_mutex_unlock(&mu->lock);
}

#else /* Non-QNX host stub (Windows/Linux tests inject custom iccoa_transport_t) */

struct iccoa_usb_aoa {
    iccoa_config_t            cfg;
    iccoa_usb_aoa_stats_t     stats;
    bool                      running;
    iccoa_apple_usb_tracker_t apple_tracker;
    iccoa_usb_apple_cb_t      on_apple_usb_change;
    void                     *apple_cb_user;
    uint16_t                  last_probed_vid;
    uint64_t                  last_probed_vid_ms;
};

static int stub_read_bulk(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms) {
    (void)impl; (void)buf; (void)max_len; (void)timeout_ms;
    return ICCOA_ERR_UNSUPPORTED;
}
static int stub_write_bulk(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    (void)impl; (void)data; (void)len; (void)timeout_ms;
    return ICCOA_ERR_UNSUPPORTED;
}
static int stub_reset_device(void *impl) {
    (void)impl;
    return ICCOA_OK;
}
static bool stub_is_connected(void *impl) {
    (void)impl;
    return false;
}
static void stub_close_session(void *impl) {
    (void)impl;
}

static const iccoa_transport_ops_t g_stub_transport_ops = {
    .read_bulk     = stub_read_bulk,
    .write_bulk    = stub_write_bulk,
    .reset_device  = stub_reset_device,
    .is_connected  = stub_is_connected,
    .close_session = stub_close_session
};

iccoa_usb_aoa_t *iccoa_usb_aoa_create(const iccoa_config_t *cfg) {
    iccoa_usb_aoa_t *u = (iccoa_usb_aoa_t *)calloc(1, sizeof(*u));
    if (!u) return NULL;
    if (cfg) u->cfg = *cfg;
    else iccoa_config_init_defaults(&u->cfg);
    return u;
}

void iccoa_usb_aoa_destroy(iccoa_usb_aoa_t *usb) {
    free(usb);
}

int iccoa_usb_aoa_start(iccoa_usb_aoa_t *usb) {
    if (!usb) return ICCOA_ERR_INVAL;
    usb->running = true;
    return ICCOA_OK;
}

void iccoa_usb_aoa_stop(iccoa_usb_aoa_t *usb) {
    if (usb) usb->running = false;
}

int iccoa_usb_aoa_wait_connected(iccoa_usb_aoa_t *usb, uint32_t timeout_ms) {
    (void)usb;
    if (timeout_ms > 0) {
        iccoa_sleep_ms(ICCOA_MIN(timeout_ms, 50u));
    }
    return ICCOA_ERR_TIMEOUT;
}

iccoa_transport_t iccoa_usb_aoa_as_transport(iccoa_usb_aoa_t *usb) {
    iccoa_transport_t t;
    t.ops  = &g_stub_transport_ops;
    t.impl = usb;
    return t;
}

void iccoa_usb_aoa_set_apple_cb(iccoa_usb_aoa_t *usb, iccoa_usb_apple_cb_t cb, void *user) {
    if (!usb) return;
    usb->on_apple_usb_change = cb;
    usb->apple_cb_user       = user;
}

bool iccoa_usb_aoa_has_apple_device(const iccoa_usb_aoa_t *usb) {
    return usb && iccoa_apple_usb_tracker_has_any(&usb->apple_tracker);
}

void iccoa_usb_aoa_record_probed_vid(iccoa_usb_aoa_t *usb, uint16_t vid, uint64_t now_ms) {
    if (!usb || vid == 0u || vid == ICCOA_USB_VID_GOOGLE || iccoa_usb_is_strictly_ignored_vid(vid)) return;
    usb->last_probed_vid       = vid;
    usb->last_probed_vid_ms    = now_ms;
    usb->stats.last_probed_vid = vid;
}

uint16_t iccoa_usb_aoa_get_last_probed_vid(const iccoa_usb_aoa_t *usb, uint64_t now_ms) {
    if (!usb || usb->last_probed_vid == 0u) return 0u;
    if (now_ms >= usb->last_probed_vid_ms &&
        (now_ms - usb->last_probed_vid_ms) <= (uint64_t)ICCOA_USB_PROBED_VID_TTL_MS) {
        return usb->last_probed_vid;
    }
    return 0u;
}

void iccoa_usb_aoa_get_stats(const iccoa_usb_aoa_t *usb, iccoa_usb_aoa_stats_t *out) {
    if (!usb || !out) return;
    *out = usb->stats;
    out->apple_usb_count = usb->apple_tracker.count;
}

#endif /* __QNX__ || __QNXNTO__ */

int iccoa_usb_aoa_probe_only(const iccoa_config_t *cfg, uint32_t wait_timeout_ms) {
    iccoa_config_t local_cfg;
    if (cfg) {
        local_cfg = *cfg;
    } else {
        iccoa_config_init_defaults(&local_cfg);
    }

    char serial[256];
    int slen = iccoa_config_format_aoa_serial(&local_cfg, serial, sizeof(serial));
    const char *strings[6] = {
        ICCOA_AOA_MANUFACTURER,
        ICCOA_AOA_MODEL,
        ICCOA_AOA_DESCRIPTION,
        ICCOA_AOA_VERSION,
        ICCOA_AOA_URI,
        (slen > 0) ? serial : ""
    };

    ICCOA_LOGI(TAG, "[PROBE] Starting AOA probe-only v%s (car_id=%s, model_id=%s, serial_len=%d)",
               ICCOA_DAEMON_VERSION, local_cfg.car_id, local_cfg.model_id, slen);
    ICCOA_LOGI(TAG, "[PROBE] Timing profile: initial_delay=%ums after51=%ums gap52=%ums pre53=%ums hold=%ums retry=%ums x %u",
               (unsigned)ICCOA_AOA_INITIAL_DELAY_MS,
               (unsigned)ICCOA_AOA_AFTER_GET_PROTO_MS,
               (unsigned)ICCOA_AOA_BETWEEN_STRINGS_MS,
               (unsigned)ICCOA_AOA_BEFORE_START_MS,
               (unsigned)ICCOA_AOA_HOLD_AFTER_START_MS,
               (unsigned)ICCOA_AOA_RETRY_INTERVAL_MS,
               (unsigned)ICCOA_AOA_MAX_ATTEMPTS);
    for (unsigned idx = 0; idx < 6u; idx++) {
        uint8_t tmp[256];
        uint32_t wlen = 0;
        (void)iccoa_aoa_encode_string_wire(strings[idx], tmp, sizeof(tmp), &wlen);
        ICCOA_LOGI(TAG, "[PROBE]   str[%u] wire_len=%u (incl NUL): '%s'",
                   idx, (unsigned)wlen, strings[idx]);
    }

    iccoa_usb_aoa_t *usb = iccoa_usb_aoa_create(&local_cfg);
    if (!usb) {
        return ICCOA_ERR_NOMEM;
    }
    int rc = iccoa_usb_aoa_start(usb);
    if (rc != ICCOA_OK) {
        iccoa_usb_aoa_destroy(usb);
        return rc;
    }

    uint32_t timeout = (wait_timeout_ms > 0u) ? wait_timeout_ms : 30000u;
    ICCOA_LOGI(TAG, "[PROBE] Waiting up to %u ms for Samsung/Android phone & AOA 0x18D1:0x2D0x...",
               (unsigned)timeout);

    uint64_t start_ms = iccoa_monotonic_ms();
    uint64_t deadline = start_ms + (uint64_t)timeout;
    uint64_t last_log_ms = start_ms;
    rc = ICCOA_ERR_TIMEOUT;
    iccoa_usb_aoa_stats_t st;
    memset(&st, 0, sizeof(st));

    for (;;) {
        uint64_t now = iccoa_monotonic_ms();
        if (now >= deadline) {
            break;
        }
        uint32_t rem = (uint32_t)(deadline - now);
        uint32_t slice = ICCOA_MIN(rem, 1000u);
        rc = iccoa_usb_aoa_wait_connected(usb, slice);
        iccoa_usb_aoa_get_stats(usb, &st);
        if (rc == ICCOA_OK && st.connected) {
            break;
        }
        if (rc != ICCOA_ERR_TIMEOUT) {
            break;
        }
        now = iccoa_monotonic_ms();
        if (now - last_log_ms < 950u && now < deadline) {
            continue;
        }
        last_log_ms = now;
        uint32_t elapsed = (uint32_t)(now - start_ms);
        uint32_t left = (now < deadline) ? (uint32_t)(deadline - now) : 0u;
        if (st.pending_probes > 0u) {
            ICCOA_LOGI(TAG, "[PROBE] Countdown %u ms left (elapsed=%u ms) | pending=%u (%04x:%04x attempts=%u/%u next_in=%u ms) switches=%llu failures=%llu",
                       (unsigned)left, (unsigned)elapsed,
                       (unsigned)st.pending_probes, st.pending_vid, st.pending_pid,
                       (unsigned)st.pending_attempt_num, (unsigned)ICCOA_AOA_MAX_ATTEMPTS,
                       (unsigned)st.next_probe_wait_ms,
                       (unsigned long long)st.aoa_switches_sent,
                       (unsigned long long)st.aoa_probe_failures);
        } else {
            ICCOA_LOGI(TAG, "[PROBE] Countdown %u ms left (elapsed=%u ms) | awaiting phone plug-in (attempts=%llu switches=%llu failures=%llu skipped_umass=%llu)",
                       (unsigned)left, (unsigned)elapsed,
                       (unsigned long long)st.aoa_probe_attempts,
                       (unsigned long long)st.aoa_switches_sent,
                       (unsigned long long)st.aoa_probe_failures,
                       (unsigned long long)st.devices_skipped_umass);
        }
    }

    iccoa_usb_aoa_get_stats(usb, &st);
    if (rc == ICCOA_OK && st.connected) {
        ICCOA_LOGI(TAG, "[PROBE PASS] AOA attached: %04x:%04x iface=%u (0xFF/0xFF/0x00) EP_IN=0x%02x EP_OUT=0x%02x attempts=%llu switches=%llu failures=%llu skipped_umass=%llu",
                   st.active_vid, st.active_pid, (unsigned)st.active_iface,
                   (unsigned)st.ep_in, (unsigned)st.ep_out,
                   (unsigned long long)st.aoa_probe_attempts,
                   (unsigned long long)st.aoa_switches_sent,
                   (unsigned long long)st.aoa_probe_failures,
                   (unsigned long long)st.devices_skipped_umass);
    } else {
        ICCOA_LOGW(TAG, "[PROBE TIMEOUT] No AOA interface attached within %u ms (rc=%s, attempts=%llu, switches=%llu, failures=%llu, skipped_umass=%llu)",
                   (unsigned)timeout, iccoa_err_str(rc),
                   (unsigned long long)st.aoa_probe_attempts,
                   (unsigned long long)st.aoa_switches_sent,
                   (unsigned long long)st.aoa_probe_failures,
                   (unsigned long long)st.devices_skipped_umass);
    }

    iccoa_usb_aoa_stop(usb);
    iccoa_usb_aoa_destroy(usb);
    return rc;
}

/* ============================================================================
 * 4. ICCOA 8-Byte Frame Multiplexer + Ch1 CreateSocketMessage + Dynamic Routing
 * ============================================================================ */

int iccoa_mux_pack_create_sock(uint8_t out[ICCOA_MUX_CREATE_SOCK_LEN],
                               const iccoa_mux_create_sock_msg_t *msg) {
    if (!out || !msg) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_wr_be32(out + 0, (uint32_t)msg->port);
    iccoa_wr_be32(out + 4, (uint32_t)msg->channel_id);
    out[8] = msg->socket_type;
    out[9] = msg->msg_type;
    return ICCOA_OK;
}

int iccoa_mux_unpack_create_sock(const uint8_t in[ICCOA_MUX_CREATE_SOCK_LEN],
                                 iccoa_mux_create_sock_msg_t *msg) {
    if (!in || !msg) {
        return ICCOA_ERR_INVAL;
    }
    msg->port        = (int32_t)iccoa_rd_be32(in + 0);
    msg->channel_id  = (int32_t)iccoa_rd_be32(in + 4);
    msg->socket_type = in[8];
    msg->msg_type    = in[9];
    return ICCOA_OK;
}

typedef struct mux_chan_entry {
    bool    active;
    int32_t port;
    uint8_t msg_type;
} mux_chan_entry_t;

#define MUX_MAX_DEFERRED_PORTS 8u

typedef struct mux_deferred_entry {
    bool    active;
    int32_t port;
    uint8_t msg_type;
} mux_deferred_entry_t;

#define MUX_READAHEAD_CAP 65536u
#define MUX_INITIAL_FRAME_CAP 65536u

struct iccoa_mux {
    iccoa_transport_t     transport;
    iccoa_mux_callbacks_t cbs;
    uint32_t              idle_timeout_ms;
    uint32_t              preauth_idle_timeout_ms;

    aoa_mutex_t           tx_lock;
    aoa_mutex_t           route_lock;

    /* Dynamic channel table indexed by channel_id (2..240) — NEVER hardcoded dispatch! */
    mux_chan_entry_t      ch_table[ICCOA_MUX_MAX_CHANNELS + 1u];

    /* P1 (v1.2) + v1.4 settling gate: Deferred peer SERVER announcements (7236 RTSP / 4321 UIBC)
     * held until AUTH is confirmed, CONTROL(57219) is bound, AND session signals control_ready
     * after the post-(AUTH+CONTROL) settling delay expires. */
    mux_deferred_entry_t  deferred[MUX_MAX_DEFERRED_PORTS];
    bool                  defer_requires_auth;
    bool                  auth_confirmed;
    bool                  control_ready;

    /* RX buffered stream state (owned by RX thread / poll_once caller) */
    uint8_t               ra_buf[MUX_READAHEAD_CAP];
    size_t                ra_pos;
    size_t                ra_len;

    uint8_t              *frame_buf;
    size_t                frame_cap;

    uint64_t              last_rx_ms;
    uint64_t              first_unmapped_rx_ms;
    bool                  watchdog_fired;
    bool                  zombie_reset_fired;

    iccoa_mux_stats_t     stats;

    /* Optional background RX thread */
    bool                  rx_running;
    bool                  rx_thread_started;
    aoa_thread_t          rx_thread;
};

static uint32_t mux_preferred_channel_for_port(int32_t port) {
    switch (port) {
        case ICCOA_PORT_CONTROL:   return 2u;
        case ICCOA_PORT_RTSP:      return 3u;
        case ICCOA_PORT_RTP:       return 4u;
        case ICCOA_PORT_UIBC:      return 5u;
        case ICCOA_PORT_MEDIA:     return 6u;
        case ICCOA_PORT_AUTH:      return 7u;
        case ICCOA_PORT_SENSOR:    return 8u;
        case ICCOA_PORT_CERT:      return 9u;
        case ICCOA_PORT_VIDEO_EXT: return 10u;
        default:                   return 0u;
    }
}

iccoa_mux_t *iccoa_mux_create(iccoa_transport_t transport,
                              const iccoa_mux_callbacks_t *cbs,
                              uint32_t idle_timeout_ms) {
    if (!transport.ops || !transport.ops->read_bulk || !transport.ops->write_bulk) {
        return NULL;
    }
    iccoa_mux_t *m = (iccoa_mux_t *)calloc(1, sizeof(*m));
    if (!m) {
        return NULL;
    }
    m->frame_buf = (uint8_t *)malloc(MUX_INITIAL_FRAME_CAP);
    if (!m->frame_buf) {
        free(m);
        return NULL;
    }
    m->frame_cap       = MUX_INITIAL_FRAME_CAP;
    m->transport       = transport;
    if (cbs) {
        m->cbs = *cbs;
    }
    m->idle_timeout_ms = (idle_timeout_ms > 0) ? idle_timeout_ms : ICCOA_USB_IDLE_TIMEOUT_MS;
    /* P1-1: Extend pre-AUTH idle timeout to 30s when running with production >=12s watchdog
     * (preserves custom short timeouts used in deterministic host unit tests). */
    m->preauth_idle_timeout_ms = (m->idle_timeout_ms >= ICCOA_USB_IDLE_TIMEOUT_MS &&
                                  m->idle_timeout_ms < ICCOA_USB_PREAUTH_IDLE_TIMEOUT_MS)
                               ? ICCOA_USB_PREAUTH_IDLE_TIMEOUT_MS
                               : m->idle_timeout_ms;
    m->last_rx_ms      = iccoa_monotonic_ms();
    aoa_mutex_init(&m->tx_lock);
    aoa_mutex_init(&m->route_lock);
    return m;
}

void iccoa_mux_destroy(iccoa_mux_t *mux) {
    if (!mux) return;
    iccoa_mux_stop_rx_thread(mux);
    aoa_mutex_destroy(&mux->route_lock);
    aoa_mutex_destroy(&mux->tx_lock);
    free(mux->frame_buf);
    free(mux);
}

void iccoa_mux_reset(iccoa_mux_t *mux) {
    if (!mux) return;
    aoa_mutex_lock(&mux->route_lock);
    memset(mux->ch_table, 0, sizeof(mux->ch_table));
    memset(mux->deferred, 0, sizeof(mux->deferred));
    mux->auth_confirmed = false;
    mux->control_ready  = false;
    mux->ra_pos         = 0;
    mux->ra_len         = 0;
    mux->last_rx_ms           = iccoa_monotonic_ms();
    mux->first_unmapped_rx_ms = 0u;
    mux->watchdog_fired       = false;
    mux->zombie_reset_fired   = false;
    aoa_mutex_unlock(&mux->route_lock);
}

void iccoa_mux_set_auth_gate(iccoa_mux_t *mux, bool require_auth) {
    if (!mux) return;
    aoa_mutex_lock(&mux->route_lock);
    mux->defer_requires_auth = require_auth;
    aoa_mutex_unlock(&mux->route_lock);
}

void iccoa_mux_set_auth_confirmed(iccoa_mux_t *mux, bool confirmed) {
    if (!mux) return;
    aoa_mutex_lock(&mux->route_lock);
    bool newly_confirmed = (confirmed && !mux->auth_confirmed);
    mux->auth_confirmed = confirmed;
    if (newly_confirmed) {
        /* Refresh idle clock when tightening 30s pre-AUTH watchdog back down to 12s */
        mux->last_rx_ms = iccoa_monotonic_ms();
    }
    aoa_mutex_unlock(&mux->route_lock);
}

void iccoa_mux_set_control_ready(iccoa_mux_t *mux, bool ready) {
    if (!mux) return;
    aoa_mutex_lock(&mux->route_lock);
    mux->control_ready = ready;
    aoa_mutex_unlock(&mux->route_lock);
}

void iccoa_mux_set_preauth_idle_timeout(iccoa_mux_t *mux, uint32_t preauth_timeout_ms) {
    if (!mux) return;
    aoa_mutex_lock(&mux->route_lock);
    mux->preauth_idle_timeout_ms = (preauth_timeout_ms > 0u) ? preauth_timeout_ms : mux->idle_timeout_ms;
    aoa_mutex_unlock(&mux->route_lock);
}

uint32_t iccoa_mux_get_effective_idle_timeout(const iccoa_mux_t *mux) {
    if (!mux) return ICCOA_USB_IDLE_TIMEOUT_MS;
    if (!mux->auth_confirmed && mux->preauth_idle_timeout_ms > mux->idle_timeout_ms) {
        return mux->preauth_idle_timeout_ms;
    }
    return mux->idle_timeout_ms;
}

bool iccoa_mux_is_port_deferred(iccoa_mux_t *mux, int32_t port) {
    if (!mux || port <= 0) return false;
    bool found = false;
    aoa_mutex_lock(&mux->route_lock);
    for (size_t i = 0; i < MUX_MAX_DEFERRED_PORTS; i++) {
        if (mux->deferred[i].active && mux->deferred[i].port == port) {
            found = true;
            break;
        }
    }
    aoa_mutex_unlock(&mux->route_lock);
    return found;
}

int iccoa_mux_bind_channel(iccoa_mux_t *mux, int32_t port, uint32_t channel_id, uint8_t msg_type) {
    if (!mux || port <= 0 || channel_id < 2u || channel_id > ICCOA_MUX_MAX_CHANNELS) {
        return ICCOA_ERR_INVAL;
    }
    aoa_mutex_lock(&mux->route_lock);
    /* Clear any stale channel previously bound to the same port */
    for (uint32_t ch = 2u; ch <= ICCOA_MUX_MAX_CHANNELS; ch++) {
        if (mux->ch_table[ch].active && mux->ch_table[ch].port == port && ch != channel_id) {
            mux->ch_table[ch].active = false;
            mux->ch_table[ch].port   = 0;
        }
    }
    mux->ch_table[channel_id].active   = true;
    mux->ch_table[channel_id].port     = port;
    mux->ch_table[channel_id].msg_type = msg_type;
    aoa_mutex_unlock(&mux->route_lock);
    return ICCOA_OK;
}

static uint32_t mux_alloc_channel_locked(iccoa_mux_t *mux, int32_t port, uint8_t msg_type) {
    /* Reuse existing channel if port already mapped */
    for (uint32_t ch = 2u; ch <= ICCOA_MUX_MAX_CHANNELS; ch++) {
        if (mux->ch_table[ch].active && mux->ch_table[ch].port == port) {
            mux->ch_table[ch].msg_type = msg_type;
            return ch;
        }
    }
    /* Prefer canonical slot if free */
    uint32_t pref = mux_preferred_channel_for_port(port);
    if (pref >= 2u && pref <= ICCOA_MUX_MAX_CHANNELS && !mux->ch_table[pref].active) {
        mux->ch_table[pref].active   = true;
        mux->ch_table[pref].port     = port;
        mux->ch_table[pref].msg_type = msg_type;
        return pref;
    }
    /* Otherwise pick first free dynamic channel 2..240 */
    for (uint32_t ch = 2u; ch <= ICCOA_MUX_MAX_CHANNELS; ch++) {
        if (!mux->ch_table[ch].active) {
            mux->ch_table[ch].active   = true;
            mux->ch_table[ch].port     = port;
            mux->ch_table[ch].msg_type = msg_type;
            return ch;
        }
    }
    return 0u;
}

uint32_t iccoa_mux_get_channel_for_port(iccoa_mux_t *mux, int32_t port) {
    if (!mux || port <= 0) return 0u;
    uint32_t found = 0u;
    aoa_mutex_lock(&mux->route_lock);
    for (uint32_t ch = 2u; ch <= ICCOA_MUX_MAX_CHANNELS; ch++) {
        if (mux->ch_table[ch].active && mux->ch_table[ch].port == port) {
            found = ch;
            break;
        }
    }
    aoa_mutex_unlock(&mux->route_lock);
    return found;
}

int32_t iccoa_mux_get_port_for_channel(iccoa_mux_t *mux, uint32_t channel_id) {
    if (!mux || channel_id < 2u || channel_id > ICCOA_MUX_MAX_CHANNELS) return 0;
    int32_t port = 0;
    aoa_mutex_lock(&mux->route_lock);
    if (mux->ch_table[channel_id].active) {
        port = mux->ch_table[channel_id].port;
    }
    aoa_mutex_unlock(&mux->route_lock);
    return port;
}

int iccoa_mux_send_channel(iccoa_mux_t *mux, uint32_t channel_id, const uint8_t *data, size_t len) {
    if (!mux || channel_id < 1u || channel_id > ICCOA_MUX_MAX_CHANNELS ||
        len > ICCOA_MUX_MAX_FRAME_LEN || (!data && len > 0)) {
        return ICCOA_ERR_INVAL;
    }

    uint8_t hdr[ICCOA_MUX_HEADER_SIZE];
    iccoa_wr_be32(hdr + 0, channel_id);
    iccoa_wr_be32(hdr + 4, (uint32_t)len);

    aoa_mutex_lock(&mux->tx_lock);
    /* P0-1 FIX (v1.2): STRICTLY TWO separate Bulk OUT transfers (NEVER coalesce header+body!).
     * Android kernel f_accessory.c acc_read() is USB-packet-oriented with NO leftover buffer;
     * S26U LK6/c.run() issues read(8) for header then read(max(len, 8)) for body, so any
     * bytes coalesced into the first Bulk OUT packet are permanently truncated by acc_read(8)! */
    int rc = mux->transport.ops->write_bulk(mux->transport.impl,
                                            hdr, sizeof(hdr),
                                            ICCOA_USB_TX_TIMEOUT_MS);
    if (rc == ICCOA_OK) {
        if (len < ICCOA_MUX_MIN_BODY_WIRE_SIZE) {
            /* STRICT ICCOA AOA MUX RULE: payload < 8B (including 0B) MUST be 0x00-padded to 8B on wire */
            uint8_t pad8[ICCOA_MUX_MIN_BODY_WIRE_SIZE];
            memset(pad8, 0, sizeof(pad8));
            if (len > 0) {
                memcpy(pad8, data, len);
            }
            rc = mux->transport.ops->write_bulk(mux->transport.impl,
                                                pad8, sizeof(pad8),
                                                ICCOA_USB_TX_TIMEOUT_MS);
            if (rc == ICCOA_OK) {
                mux->stats.padded_frames_tx++;
            }
        } else {
            rc = mux->transport.ops->write_bulk(mux->transport.impl,
                                                data, len,
                                                ICCOA_USB_TX_TIMEOUT_MS);
        }
    }

    if (rc == ICCOA_OK) {
        mux->stats.frames_tx++;
        mux->stats.bytes_tx += (uint64_t)(ICCOA_MUX_HEADER_SIZE +
                               ((len < ICCOA_MUX_MIN_BODY_WIRE_SIZE) ? ICCOA_MUX_MIN_BODY_WIRE_SIZE : len));
        if (channel_id == ICCOA_MUX_CH_CONTROL_MUX) {
            mux->stats.ch1_msgs_tx++;
        }
    }
    aoa_mutex_unlock(&mux->tx_lock);
    return rc;
}

int iccoa_mux_send_port(iccoa_mux_t *mux, int32_t port, const uint8_t *data, size_t len) {
    uint32_t ch = iccoa_mux_get_channel_for_port(mux, port);
    if (ch == 0u) {
        return ICCOA_ERR_NOT_FOUND;
    }
    return iccoa_mux_send_channel(mux, ch, data, len);
}

int iccoa_mux_request_channel(iccoa_mux_t *mux, int32_t port, uint8_t msg_type) {
    if (!mux || port <= 0) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_mux_create_sock_msg_t msg;
    msg.port        = port;
    msg.channel_id  = -1;
    msg.socket_type = ICCOA_MUX_SOCK_TYPE_SERVER;
    msg.msg_type    = msg_type;

    uint8_t wire[ICCOA_MUX_CREATE_SOCK_LEN];
    (void)iccoa_mux_pack_create_sock(wire, &msg);
    ICCOA_LOGD(TAG, "Mux Ch1 TX CreateSocket SERVER(1) port=%d ch=-1 msg_type=%u",
               (int)port, (unsigned)msg_type);
    return iccoa_mux_send_channel(mux, ICCOA_MUX_CH_CONTROL_MUX, wire, sizeof(wire));
}

static bool mux_record_deferred_locked(iccoa_mux_t *mux, int32_t port, uint8_t msg_type) {
    for (size_t i = 0; i < MUX_MAX_DEFERRED_PORTS; i++) {
        if (mux->deferred[i].active && mux->deferred[i].port == port) {
            mux->deferred[i].msg_type = msg_type;
            return true;
        }
    }
    for (size_t i = 0; i < MUX_MAX_DEFERRED_PORTS; i++) {
        if (!mux->deferred[i].active) {
            mux->deferred[i].active   = true;
            mux->deferred[i].port     = port;
            mux->deferred[i].msg_type = msg_type;
            return true;
        }
    }
    return false;
}

int iccoa_mux_activate_deferred_port(iccoa_mux_t *mux, int32_t port) {
    if (!mux || port <= 0) {
        return ICCOA_ERR_INVAL;
    }
    bool found = false;
    uint8_t msg_type = ICCOA_MUX_MSG_TYPE_RAW;
    uint32_t assigned = 0u;

    aoa_mutex_lock(&mux->route_lock);
    for (size_t i = 0; i < MUX_MAX_DEFERRED_PORTS; i++) {
        if (mux->deferred[i].active && mux->deferred[i].port == port) {
            found = true;
            msg_type = mux->deferred[i].msg_type;
            mux->deferred[i].active = false;
            mux->deferred[i].port   = 0;
            break;
        }
    }
    if (found) {
        assigned = mux_alloc_channel_locked(mux, port, msg_type);
    }
    aoa_mutex_unlock(&mux->route_lock);

    if (!found) {
        return ICCOA_ERR_NOT_FOUND;
    }
    if (assigned == 0u) {
        ICCOA_LOGE(TAG, "Mux channel table full activating deferred port=%d", (int)port);
        return ICCOA_ERR_OVERFLOW;
    }

    iccoa_mux_create_sock_msg_t cli;
    cli.port        = port;
    cli.channel_id  = (int32_t)assigned;
    cli.socket_type = ICCOA_MUX_SOCK_TYPE_CLIENT;
    cli.msg_type    = msg_type;
    uint8_t wire[ICCOA_MUX_CREATE_SOCK_LEN];
    (void)iccoa_mux_pack_create_sock(wire, &cli);
    int rc = iccoa_mux_send_channel(mux, ICCOA_MUX_CH_CONTROL_MUX, wire, sizeof(wire));
    ICCOA_LOGI(TAG, "Mux activated deferred channel ch=%u <-> port=%d (TX sockType=CLIENT(2), msgType=%u)",
               (unsigned)assigned, (int)port, (unsigned)msg_type);
    if (mux->cbs.on_channel_open) {
        mux->cbs.on_channel_open(mux->cbs.user, port, assigned, msg_type);
    }
    return rc;
}

int iccoa_mux_activate_all_deferred(iccoa_mux_t *mux) {
    if (!mux) {
        return ICCOA_ERR_INVAL;
    }
    int activated = 0;
    /* Deterministic activation order: RTSP(7236) -> UIBC(4321) -> any other deferred port */
    if (iccoa_mux_activate_deferred_port(mux, ICCOA_PORT_RTSP) == ICCOA_OK) {
        activated++;
    }
    if (iccoa_mux_activate_deferred_port(mux, ICCOA_PORT_UIBC) == ICCOA_OK) {
        activated++;
    }
    for (;;) {
        int32_t next_port = 0;
        aoa_mutex_lock(&mux->route_lock);
        for (size_t i = 0; i < MUX_MAX_DEFERRED_PORTS; i++) {
            if (mux->deferred[i].active) {
                next_port = mux->deferred[i].port;
                break;
            }
        }
        aoa_mutex_unlock(&mux->route_lock);
        if (next_port <= 0) {
            break;
        }
        if (iccoa_mux_activate_deferred_port(mux, next_port) == ICCOA_OK) {
            activated++;
        } else {
            break;
        }
    }
    return activated;
}

static void mux_handle_ch1_control(iccoa_mux_t *mux, const uint8_t *payload, size_t len) {
    if (len < ICCOA_MUX_CREATE_SOCK_LEN) {
        ICCOA_LOGW(TAG, "Mux Ch1 message too short (%u B)", (unsigned)len);
        return;
    }
    iccoa_mux_create_sock_msg_t m;
    (void)iccoa_mux_unpack_create_sock(payload, &m);
    mux->stats.ch1_msgs_rx++;

    ICCOA_LOGD(TAG, "Mux Ch1 RX CreateSocket port=%d ch=%d sock_type=%u msg_type=%u",
               (int)m.port, (int)m.channel_id, (unsigned)m.socket_type, (unsigned)m.msg_type);

    if (m.socket_type == ICCOA_MUX_SOCK_TYPE_CLOSE) {
        uint32_t closed_ch = 0u;
        int32_t  closed_port = m.port;
        aoa_mutex_lock(&mux->route_lock);
        if (m.channel_id >= 2 && m.channel_id <= (int32_t)ICCOA_MUX_MAX_CHANNELS) {
            closed_ch = (uint32_t)m.channel_id;
            if (closed_port <= 0) {
                closed_port = mux->ch_table[closed_ch].port;
            }
            mux->ch_table[closed_ch].active = false;
            mux->ch_table[closed_ch].port   = 0;
        } else if (m.port > 0) {
            for (uint32_t ch = 2u; ch <= ICCOA_MUX_MAX_CHANNELS; ch++) {
                if (mux->ch_table[ch].active && mux->ch_table[ch].port == m.port) {
                    closed_ch = ch;
                    mux->ch_table[ch].active = false;
                    mux->ch_table[ch].port   = 0;
                    break;
                }
            }
        }
        aoa_mutex_unlock(&mux->route_lock);
        if (closed_ch != 0u && mux->cbs.on_channel_close) {
            mux->cbs.on_channel_close(mux->cbs.user, closed_port, closed_ch);
        }
        return;
    }

    if (m.port <= 0) {
        return;
    }

    if (m.channel_id <= 0) {
        /* P1 FIX (v1.2) + v1.4 settling gate: S26U LK6/a.c() pre-advertises 7236(RTSP) &
         * 4321(UIBC) BEFORE AUTH, and non-Samsung peers may advertise them during the post-AUTH
         * settling window. Defer sockType=CLIENT(2) until AUTH + CONTROL(57219) + control_ready! */
        if (m.port == ICCOA_PORT_RTSP || m.port == ICCOA_PORT_UIBC) {
            bool ctrl_bound = (iccoa_mux_get_channel_for_port(mux, ICCOA_PORT_CONTROL) != 0u);
            aoa_mutex_lock(&mux->route_lock);
            bool gate_open = (!mux->defer_requires_auth) ||
                             (mux->auth_confirmed && mux->control_ready && ctrl_bound);
            bool should_defer = !gate_open;
            if (should_defer) {
                (void)mux_record_deferred_locked(mux, m.port, m.msg_type);
            }
            aoa_mutex_unlock(&mux->route_lock);

            if (should_defer) {
                ICCOA_LOGI(TAG, "Mux deferred peer SERVER(1) port=%d (msg_type=%u) until AUTH + CONTROL(57219) settling gate opens",
                           (int)m.port, (unsigned)m.msg_type);
                if (mux->cbs.on_channel_deferred) {
                    mux->cbs.on_channel_deferred(mux->cbs.user, m.port, m.msg_type);
                }
                return;
            }
        }

        /* Peer SERVER(1) ready now: allocate dynamic channel & reply CLIENT(2) */
        aoa_mutex_lock(&mux->route_lock);
        uint32_t assigned = mux_alloc_channel_locked(mux, m.port, m.msg_type);
        aoa_mutex_unlock(&mux->route_lock);
        if (assigned == 0u) {
            ICCOA_LOGE(TAG, "Mux channel table full for port=%d", (int)m.port);
            return;
        }
        iccoa_mux_create_sock_msg_t cli;
        cli.port        = m.port;
        cli.channel_id  = (int32_t)assigned;
        cli.socket_type = ICCOA_MUX_SOCK_TYPE_CLIENT;
        cli.msg_type    = m.msg_type;
        uint8_t wire[ICCOA_MUX_CREATE_SOCK_LEN];
        (void)iccoa_mux_pack_create_sock(wire, &cli);
        (void)iccoa_mux_send_channel(mux, ICCOA_MUX_CH_CONTROL_MUX, wire, sizeof(wire));
        ICCOA_LOGI(TAG, "Mux bound dynamic channel ch=%u <-> port=%d (peer SERVER -> TX CLIENT)",
                   (unsigned)assigned, (int)m.port);
        if (mux->cbs.on_channel_open) {
            mux->cbs.on_channel_open(mux->cbs.user, m.port, assigned, m.msg_type);
        }
    } else if (m.channel_id >= 2 && m.channel_id <= (int32_t)ICCOA_MUX_MAX_CHANNELS) {
        /* Peer assigned a dynamic channel_id (NEVER assume hardcoded ch==4 or ch==7!) */
        uint32_t ch = (uint32_t)m.channel_id;
        (void)iccoa_mux_bind_channel(mux, m.port, ch, m.msg_type);
        ICCOA_LOGI(TAG, "Mux bound dynamic channel ch=%u <-> port=%d (peer CLIENT/ASSIGN)",
                   (unsigned)ch, (int)m.port);
        if (mux->cbs.on_channel_open) {
            mux->cbs.on_channel_open(mux->cbs.user, m.port, ch, m.msg_type);
        }
    }
}

/* Read exact `need` bytes using internal readahead buffer.
 * If allow_initial_timeout is true and 0 bytes have been read when transport returns 0,
 * returns 0 (idle timeout).
 * P1-2 FIX: Even after partial frame bytes arrive (got > 0 or body read), enforces the
 * mux idle watchdog timeout & transport disconnect check so a truncated/stalled frame
 * can NEVER hang the daemon or block SIGTERM / 12s USB reset self-healing! */
static int mux_read_exact(iccoa_mux_t *mux, uint8_t *dst, size_t need,
                          uint32_t timeout_ms, bool allow_initial_timeout) {
    size_t got = 0;
    uint32_t slice_ms = (timeout_ms > 200u) ? 200u : timeout_ms;
    while (got < need) {
        if (mux->ra_pos < mux->ra_len) {
            size_t avail = mux->ra_len - mux->ra_pos;
            size_t take  = ICCOA_MIN(avail, need - got);
            memcpy(dst + got, mux->ra_buf + mux->ra_pos, take);
            mux->ra_pos += take;
            got += take;
            continue;
        }
        mux->ra_pos = 0;
        mux->ra_len = 0;

        int n;
        if ((need - got) >= 4096u) {
            n = mux->transport.ops->read_bulk(mux->transport.impl,
                                              dst + got, need - got, slice_ms);
        } else {
            n = mux->transport.ops->read_bulk(mux->transport.impl,
                                              mux->ra_buf, sizeof(mux->ra_buf), slice_ms);
        }

        if (n < 0) {
            return n;
        }
        if (n == 0) {
            if (got == 0 && allow_initial_timeout) {
                return 0;
            }
            if (mux->transport.ops->is_connected &&
                !mux->transport.ops->is_connected(mux->transport.impl)) {
                return ICCOA_ERR_IO;
            }
            int wrc = iccoa_mux_check_watchdog(mux, iccoa_monotonic_ms());
            if (wrc != ICCOA_OK) {
                return wrc;
            }
            if (slice_ms == 0u) {
                iccoa_sleep_ms(1u);
            }
            continue;
        }

        if ((need - got) >= 4096u) {
            got += (size_t)n;
        } else {
            mux->ra_len = (size_t)n;
        }
        mux->last_rx_ms = iccoa_monotonic_ms();
    }
    return 1;
}

int iccoa_mux_poll_once(iccoa_mux_t *mux, uint32_t timeout_ms) {
    if (!mux) return ICCOA_ERR_INVAL;

    uint8_t hdr[ICCOA_MUX_HEADER_SIZE];
    int rc = mux_read_exact(mux, hdr, sizeof(hdr), timeout_ms, true);
    if (rc <= 0) {
        if (rc < 0 && !mux->watchdog_fired && mux->cbs.on_disconnect) {
            mux->cbs.on_disconnect(mux->cbs.user, rc);
        }
        return rc;
    }

    uint32_t channel_id  = iccoa_rd_be32(hdr + 0);
    uint32_t payload_len = iccoa_rd_be32(hdr + 4);

    if (channel_id < 1u || channel_id > ICCOA_MUX_MAX_CHANNELS ||
        payload_len > ICCOA_MUX_MAX_FRAME_LEN) {
        uint8_t dump32[32];
        memcpy(dump32, hdr, ICCOA_MUX_HEADER_SIZE);
        size_t avail_ra = (mux->ra_pos < mux->ra_len) ? (mux->ra_len - mux->ra_pos) : 0u;
        size_t extra    = ICCOA_MIN(avail_ra, sizeof(dump32) - ICCOA_MUX_HEADER_SIZE);
        if (extra > 0u) {
            memcpy(dump32 + ICCOA_MUX_HEADER_SIZE, mux->ra_buf + mux->ra_pos, extra);
        }
        ICCOA_LOGE(TAG, "Invalid Mux frame header: ch=%u len=%u (ra_avail=%u)",
                   (unsigned)channel_id, (unsigned)payload_len, (unsigned)avail_ra);
        iccoa_log_hexdump(ICCOA_LOG_ERROR, TAG, "Invalid Mux frame raw32",
                          dump32, ICCOA_MUX_HEADER_SIZE + extra);
        if (mux->cbs.on_disconnect) {
            mux->cbs.on_disconnect(mux->cbs.user, ICCOA_ERR_PROTO);
        }
        return ICCOA_ERR_PROTO;
    }

    /* STRICT ICCOA AOA MUX RULE: wire payload consumes max(payload_len, 8) bytes,
     * delivering only the first payload_len bytes upward! */
    size_t wire_len = (payload_len < ICCOA_MUX_MIN_BODY_WIRE_SIZE)
                    ? ICCOA_MUX_MIN_BODY_WIRE_SIZE
                    : (size_t)payload_len;

    if (wire_len > mux->frame_cap) {
        uint8_t *grown = (uint8_t *)realloc(mux->frame_buf, wire_len);
        if (!grown) {
            return ICCOA_ERR_NOMEM;
        }
        mux->frame_buf = grown;
        mux->frame_cap = wire_len;
    }

    uint32_t body_timeout = (timeout_ms == 0u) ? 0u : 200u;
    rc = mux_read_exact(mux, mux->frame_buf, wire_len, body_timeout, false);
    if (rc <= 0) {
        int err = (rc < 0) ? rc : ICCOA_ERR_IO;
        if (!mux->watchdog_fired && mux->cbs.on_disconnect) {
            mux->cbs.on_disconnect(mux->cbs.user, err);
        }
        return err;
    }

    mux->stats.frames_rx++;
    mux->stats.bytes_rx += (uint64_t)(ICCOA_MUX_HEADER_SIZE + wire_len);
    if (payload_len < ICCOA_MUX_MIN_BODY_WIRE_SIZE) {
        mux->stats.padded_frames_rx++;
    }

    if (channel_id == ICCOA_MUX_CH_CONTROL_MUX) {
        mux_handle_ch1_control(mux, mux->frame_buf, (size_t)payload_len);
    } else {
        int32_t port = iccoa_mux_get_port_for_channel(mux, channel_id);
        if (port <= 0) {
            mux->stats.unmapped_channel_drops++;
            if (mux->stats.ch1_msgs_rx == 0u && mux->first_unmapped_rx_ms == 0u) {
                mux->first_unmapped_rx_ms = iccoa_monotonic_ms();
            }
            ICCOA_LOGW(TAG, "Dropping %u B on unmapped dynamic channel %u",
                       (unsigned)payload_len, (unsigned)channel_id);
        } else if (mux->cbs.on_channel_data) {
            mux->cbs.on_channel_data(mux->cbs.user, port, channel_id,
                                     mux->frame_buf, (size_t)payload_len);
        }
    }
    return 1;
}

int iccoa_mux_check_watchdog(iccoa_mux_t *mux, uint64_t now_ms) {
    if (!mux) return ICCOA_ERR_INVAL;
    if (mux->watchdog_fired) {
        return mux->zombie_reset_fired ? ICCOA_ERR_PROTO : ICCOA_ERR_TIMEOUT;
    }

    /* v1.6 P1-2 FIX: Zombie 18d1:2d00 fast self-healing.
     * If residual unmapped dynamic channel data (e.g. old ch=4 RTP) arrives after attach
     * with ZERO Ch1 control frames for >= 2500ms, immediately flag PROTO_ERROR so main.c
     * issues reset_device() in ~2.5s instead of waiting 12s watchdog / 20.8s black screen! */
    if (mux->stats.ch1_msgs_rx == 0u &&
        mux->stats.unmapped_channel_drops > 0u &&
        mux->first_unmapped_rx_ms != 0u &&
        now_ms >= mux->first_unmapped_rx_ms &&
        (now_ms - mux->first_unmapped_rx_ms) >= (uint64_t)ICCOA_MUX_ZOMBIE_NO_CH1_MS) {
        mux->watchdog_fired     = true;
        mux->zombie_reset_fired = true;
        mux->stats.watchdog_timeouts++;
        ICCOA_LOGW(TAG, "Zombie AOA detected: %llu unmapped dynamic channel frame(s) with 0 Ch1 frames for >= %u ms -> PROTO_ERROR (requesting fast USB reset)",
                   (unsigned long long)mux->stats.unmapped_channel_drops,
                   (unsigned)ICCOA_MUX_ZOMBIE_NO_CH1_MS);
        if (mux->cbs.on_disconnect) {
            mux->cbs.on_disconnect(mux->cbs.user, ICCOA_ERR_PROTO);
        }
        return ICCOA_ERR_PROTO;
    }

    uint32_t eff_idle_ms = iccoa_mux_get_effective_idle_timeout(mux);
    if (now_ms >= mux->last_rx_ms && (now_ms - mux->last_rx_ms) >= (uint64_t)eff_idle_ms) {
        mux->watchdog_fired = true;
        mux->stats.watchdog_timeouts++;
        ICCOA_LOGW(TAG, "USB AOA read idle watchdog expired (%u ms, auth=%d) -> triggering device reset",
                   (unsigned)eff_idle_ms, mux->auth_confirmed ? 1 : 0);
        if (mux->transport.ops->reset_device) {
            (void)mux->transport.ops->reset_device(mux->transport.impl);
        }
        if (mux->cbs.on_disconnect) {
            mux->cbs.on_disconnect(mux->cbs.user, ICCOA_ERR_TIMEOUT);
        }
        return ICCOA_ERR_TIMEOUT;
    }
    return ICCOA_OK;
}

#ifdef _WIN32
static DWORD WINAPI mux_rx_thread_fn(LPVOID arg)
#else
static void *mux_rx_thread_fn(void *arg)
#endif
{
    iccoa_mux_t *mux = (iccoa_mux_t *)arg;
#ifndef _WIN32
    aoa_set_thread_priority_qnx(ICCOA_USB_WORKER_PRIO);
#endif
    while (mux->rx_running) {
        int rc = iccoa_mux_poll_once(mux, 100u);
        if (rc < 0) {
            break;
        }
        if (rc == 0) {
            if (iccoa_mux_check_watchdog(mux, iccoa_monotonic_ms()) != ICCOA_OK) {
                break;
            }
        }
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

int iccoa_mux_start_rx_thread(iccoa_mux_t *mux) {
    if (!mux) return ICCOA_ERR_INVAL;
    if (mux->rx_thread_started) return ICCOA_OK;
    mux->rx_running = true;
    mux->last_rx_ms = iccoa_monotonic_ms();
    mux->watchdog_fired = false;
#ifdef _WIN32
    mux->rx_thread = CreateThread(NULL, 0, mux_rx_thread_fn, mux, 0, NULL);
    if (!mux->rx_thread) {
        mux->rx_running = false;
        return ICCOA_ERR_IO;
    }
#else
    if (pthread_create(&mux->rx_thread, NULL, mux_rx_thread_fn, mux) != 0) {
        mux->rx_running = false;
        return ICCOA_ERR_IO;
    }
#endif
    mux->rx_thread_started = true;
    return ICCOA_OK;
}

void iccoa_mux_stop_rx_thread(iccoa_mux_t *mux) {
    if (!mux || !mux->rx_thread_started) return;
    mux->rx_running = false;
    if (mux->transport.ops->close_session) {
        mux->transport.ops->close_session(mux->transport.impl);
    }
#ifdef _WIN32
    WaitForSingleObject(mux->rx_thread, 3000);
    CloseHandle(mux->rx_thread);
    mux->rx_thread = NULL;
#else
    (void)pthread_join(mux->rx_thread, NULL);
#endif
    mux->rx_thread_started = false;
}

uint64_t iccoa_mux_get_last_rx_ms(iccoa_mux_t *mux) {
    return mux ? mux->last_rx_ms : 0u;
}

void iccoa_mux_get_stats(iccoa_mux_t *mux, iccoa_mux_stats_t *out) {
    if (!mux || !out) return;
    aoa_mutex_lock(&mux->tx_lock);
    *out = mux->stats;
    aoa_mutex_unlock(&mux->tx_lock);
}
