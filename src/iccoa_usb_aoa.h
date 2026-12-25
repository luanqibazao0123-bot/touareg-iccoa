/**
 * @file iccoa_usb_aoa.h
 * @brief Native QNX 6.6 USB Host AOA (/lib/libusbdi.so.2) transport, injectable
 *        abstract transport layer for host E2E tests, and ICCOA 8-byte BE frame
 *        multiplexer with Ch1 10-byte CreateSocketMessage & dynamic port routing.
 *
 * Real-car QNX 6.6 / MH2p P2878 parameters (aligned with OEM /eso/bin/apps/gal):
 *   - USB stack path : "/dev/io-usb/io-usb"
 *   - RX Bulk IN     : 4 x 16,384 B async URBs, URB_DIR_IN | URB_SHORT_XFER_OK, USBD_TIME_INFINITY
 *   - TX Bulk OUT    : 4 concurrent 16,384 B DMA buffers, URB_DIR_OUT | URB_SHORT_XFER_OK, 5000 ms
 *   - DMA memory     : mandatory usbd_alloc() / usbd_alloc_urb(NULL)
 *   - STALL recovery : automatic usbd_reset_pipe()
 *   - Worker prio    : 16 (reader/writer threads)
 *   - Safe filtering : recognizes Samsung 0x04E8 + Google/OPPO/OnePlus/Realme/Xiaomi/vivo/Meizu/New-Honor/ZTE/Lenovo,
 *                      NEVER probes or attaches Apple (0x05AC) (passive zero-intrusion tracking only),
 *                      Huawei HiCar (0x12D1), Honor HiCar (0x339B), Hubs (0x09), or pure Mass Storage (0x08)!
 *   - AOA interface  : claims ONLY bInterfaceClass=0xFF / SubClass=0xFF / Protocol=0x00
 *                      (Interface 0) on 0x18D1:0x2D00/2D01/2D04/2D05 (never steals ADB MI_01!).
 */
#ifndef ICCOA_USB_AOA_H
#define ICCOA_USB_AOA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. USB AOA & Multiplexer Protocol Constants
 * ============================================================================ */

#define ICCOA_USB_STACK_PATH         "/dev/io-usb/io-usb"

/* Real-car /eso/bin/apps/gal proven USB Bulk transfer parameters:
 * Tegra xHCI has no MULTI_XFER (1 active URB at a time); 4 x 16KiB URBs saturate
 * full USB 2.0 HS bandwidth while minimizing abort callback storms, and USBD_TIME_INFINITY
 * eliminates the io-usb 999ms-tick timeout/xring_reset dirty-slab storm. */
#define ICCOA_USB_RX_URB_COUNT       4u
#define ICCOA_USB_RX_URBS            ICCOA_USB_RX_URB_COUNT
#define ICCOA_USB_RX_URB_SIZE        16384u
#define ICCOA_USB_RX_TIMEOUT_MS      0xFFFFFFFFu /* USBD_TIME_INFINITY */

/* v1.5 P1 USB RX stability: 2 MiB ring + hardware NAK backpressure (zero silent byte drops).
 * Pause resubmitting a completed RX URB slot when ring free space drops below 64 KiB
 * (guaranteed >= 32 KiB and safely accommodates up to 3 other in-flight 16 KiB URBs = 48 KiB
 * without ever overflowing the 2 MiB ring). */
#define ICCOA_USB_RX_RING_CAP              (2u * 1024u * 1024u)
#define ICCOA_USB_RX_BACKPRESSURE_MIN_FREE (64u * 1024u)

/* v1.5 P1 transient 18d1:2d00 (ADB flip glitch) debounce; 18d1:2d01 keeps 0ms immediate attach */
#define ICCOA_AOA_2D00_DEBOUNCE_MS         250u

#define ICCOA_USB_TX_URB_COUNT       4u
#define ICCOA_USB_TX_URB_SIZE        16384u
#define ICCOA_USB_TX_TIMEOUT_MS      5000u

#define ICCOA_USB_CTRL_TIMEOUT_MS    1000u
#define ICCOA_USB_WORKER_PRIO        16

/* USB AOA vendor control requests */
#define ICCOA_AOA_REQ_GET_PROTOCOL   51u /* 0x33 IN, 2B LE */
#define ICCOA_AOA_REQ_SEND_STRING    52u /* 0x34 OUT, wIndex=0..5, NUL-terminated UTF-8 (strlen+1, OEM gal 0x11b56c) */
#define ICCOA_AOA_REQ_START          53u /* 0x35 OUT, 0B (allocated DMA ptr, len=0) */

/* AOA async probe & retry state machine timings (eliminates mediaconnector t=+4ms race) */
#define ICCOA_AOA_INITIAL_DELAY_MS    400u  /* Wait 400ms so mediaconnector one-shot doAOATest() finishes first */
#define ICCOA_AOA_AFTER_GET_PROTO_MS  15u   /* Delay after bRequest=51 before 6x bRequest=52 */
#define ICCOA_AOA_BETWEEN_STRINGS_MS  10u   /* Interval between consecutive bRequest=52 packets */
#define ICCOA_AOA_BEFORE_START_MS     20u   /* Delay after final bRequest=52 before bRequest=53 */
#define ICCOA_AOA_HOLD_AFTER_START_MS 300u  /* Keep usbd_attach handle resident after bRequest=53 */
#define ICCOA_AOA_RETRY_INTERVAL_MS   5000u /* Auto-retry every 5s if device stays non-AOA */
#define ICCOA_AOA_MAX_ATTEMPTS        12u   /* Up to 12 attempts (~60s window for OriginOS 6 unlock/consent) */
#define ICCOA_AOA_PROBE_MAX_SLOTS     8u
#define ICCOA_AOA_MAX_IFACES_PER_SLOT 4u

/* Portable QNX libusbdi URB status bitmasks (mirrored from <sys/usbdi.h> for host tests) */
#define ICCOA_USBD_URB_STATUS_MASK     0xFF000000u
#define ICCOA_USBD_USB_STATUS_MASK     0x00FFFFFFu
#define ICCOA_USBD_STATUS_INPROG       0x00000000u
#define ICCOA_USBD_STATUS_CMP          0x01000000u
#define ICCOA_USBD_STATUS_CMP_ERR      0x02000000u
#define ICCOA_USBD_STATUS_TIMEOUT      0x04000000u
#define ICCOA_USBD_STATUS_ABORTED      0x08000000u
#define ICCOA_USBD_STATUS_STALL        0x00000004u
#define ICCOA_USBD_STATUS_DEV_NOANSWER 0x00000005u
#define ICCOA_USBD_TIME_INFINITY       0xFFFFFFFFu

/* Passive zero-intrusion Apple (0x05AC) device tracking capacity */
#define ICCOA_USB_APPLE_MAX_DEVS       8u

/* Strictly ignored USB VIDs (NEVER usbd_attach, NEVER send AOA 51/52/53!):
 *   - 0x05AC : Apple CarPlay (passive zero-intrusion tracking only)
 *   - 0x12D1 : Huawei HiCar (coexistence: handled exclusively by touareg_hicard)
 *   - 0x339B : Honor HiCar (coexistence: handled exclusively by touareg_hicard) */
#define ICCOA_USB_VID_APPLE          0x05ACu
#define ICCOA_USB_VID_HUAWEI         0x12D1u
#define ICCOA_USB_VID_HONOR_HICAR    0x339Bu

/* Known ICCOA Android phone USB VIDs (strictly excludes Apple 0x05AC & HiCar 0x12D1/0x339B!) */
#define ICCOA_USB_VID_OPPO           0x22D9u
#define ICCOA_USB_VID_ONEPLUS        0x2A70u
#define ICCOA_USB_VID_REALME         0x2AE5u
#define ICCOA_USB_VID_XIAOMI         0x2717u
#define ICCOA_USB_VID_VIVO           0x2D95u
#define ICCOA_USB_VID_MEIZU          0x2A45u
#define ICCOA_USB_VID_HTC            0x0BB4u
#define ICCOA_USB_VID_HONOR          0x29A9u
#define ICCOA_USB_VID_HONOR_NEW      0x351Du
#define ICCOA_USB_VID_ZTE            0x19D2u
#define ICCOA_USB_VID_LENOVO         0x17EFu
#define ICCOA_USB_VID_MOTOROLA       0x22B8u
#define ICCOA_USB_VID_SONY           0x0FCEu

/* Pre-AOA probed VID cache TTL (survives 0xXXXX -> 0x18D1:2D0x re-enumeration) */
#define ICCOA_USB_PROBED_VID_TTL_MS  30000u

/* Multiplexer framing limits */
#define ICCOA_MUX_HEADER_SIZE        8u
#define ICCOA_MUX_MIN_BODY_WIRE_SIZE 8u
#define ICCOA_MUX_MAX_CHANNELS       240u
#define ICCOA_MUX_CH_CONTROL_MUX     1u
#define ICCOA_MUX_MAX_FRAME_LEN      (64u * 1024u * 1024u) /* 64 MiB */
#define ICCOA_MUX_CREATE_SOCK_LEN    10u
/* v1.6 P1-2: Zombie 18d1:2d00 fast-recovery window when unmapped dynamic channel frames
 * arrive with zero Ch1 control frames (avoids 12s watchdog / 20.8s black screen!). */
#define ICCOA_MUX_ZOMBIE_NO_CH1_MS   2500u

/* Ch1 CreateSocketMessage fields (>iiBB):
 *   socketType: 1 = SERVER (peer announces listening/server side with ch=-1)
 *               2 = CLIENT (sender assigns ch>=2; peer connects 127.0.0.1:port immediately!)
 *               3 = CLOSE  (optional close hint) */
#define ICCOA_MUX_SOCK_TYPE_SERVER   1u
#define ICCOA_MUX_SOCK_TYPE_CLIENT   2u
#define ICCOA_MUX_SOCK_TYPE_CLOSE    3u
/* Backward-compatible aliases */
#define ICCOA_MUX_SOCK_TYPE_REQ      ICCOA_MUX_SOCK_TYPE_SERVER
#define ICCOA_MUX_SOCK_TYPE_ACK      ICCOA_MUX_SOCK_TYPE_CLIENT

#define ICCOA_MUX_MSG_TYPE_UCAR      1u
#define ICCOA_MUX_MSG_TYPE_RAW       2u

/* ============================================================================
 * 2. Pure Device & Interface Filtering Helpers (Host-Testable & QNX-Used)
 * ============================================================================ */

/* Returns true if VID:PID is an already-switched Google AOA Accessory device
 * (0x18D1:0x2D00/2D01/2D04/2D05). */
bool iccoa_usb_is_aoa_device(uint16_t vid, uint16_t pid);

/* Returns true if VID is strictly ignored at Apple-grade zero-intrusion level
 * (Apple CarPlay 0x05AC, Huawei HiCar 0x12D1, Honor HiCar 0x339B):
 * NEVER usbd_attach()-ed and NEVER probed with AOA 51/52/53! */
bool iccoa_usb_is_strictly_ignored_vid(uint16_t vid);

/* Returns true if VID is a known ICCOA Android smartphone vendor (incl. Samsung 0x04E8;
 * strictly excludes Apple 0x05AC, Huawei 0x12D1, and Honor HiCar 0x339B). */
bool iccoa_usb_is_supported_phone_vid(uint16_t vid);

/* Returns true if VID is a phone-only vendor whose default charge-only mode may expose
 * a built-in driver CD-ROM (Mass Storage 0x08, e.g. vivo/iQOO 0x2D95) and thus should be
 * allowed into read-only AOA_GET_PROTOCOL(51) probing. Strictly FALSE for Samsung 0x04E8
 * (shares VID with T7 SSD / USB flash drives) and all unknown/storage VIDs. */
bool iccoa_usb_vid_allows_umass_aoa_probe(uint16_t vid);

/* Returns true if the enumerated USB device should be probed with AOA 51/52/53.
 * Strictly rejects Apple (0x05AC), Huawei HiCar (0x12D1), Honor HiCar (0x339B),
 * USB Hubs (class 0x09), already-AOA devices, and pure Mass Storage devices
 * (every interface has bInterfaceClass == 0x08, e.g. Samsung T7 SSD / USB flash drives),
 * except phone-only vendors such as vivo/iQOO (0x2D95) whose charge-only virtual CD-ROM
 * responds safely to read-only AOA_GET_PROTOCOL(51). */
bool iccoa_usb_should_probe_aoa(uint16_t vid, uint16_t pid,
                                uint8_t dev_class,
                                const uint8_t *iface_classes, size_t num_ifaces);

/* Returns true iff the interface descriptor matches the Google AOA data interface:
 * bInterfaceClass == 0xFF && bInterfaceSubClass == 0xFF && bInterfaceProtocol == 0x00.
 * Strictly excludes ADB interface (0xFF/0x42/0x01) and USB Audio (0x01). */
bool iccoa_usb_is_aoa_data_interface(uint8_t iface_class, uint8_t iface_subclass, uint8_t iface_proto);

/* Encode an AOA_SEND_STRING (bRequest=52) UTF-8 string into DMA wire buffer WITH
 * mandatory trailing NUL byte (wire_len = min(strlen(str), 255) + 1), strictly
 * aligned with Google AOA 1.0/2.0 & P2878 OEM /eso/bin/apps/gal @ 0x11b56c. */
int iccoa_aoa_encode_string_wire(const char *str,
                                 uint8_t *out_buf, size_t out_cap,
                                 uint32_t *out_wire_len);

/* Strict QNX libusbdi URB completion validator:
 * requires io_rc == 0 && st_rc == 0 && (status & 0xFF000000) == USBD_STATUS_CMP &&
 * (status & 0x00FFFFFF) == 0, plus xlen == req_len for OUT transfers with req_len > 0.
 * Rejects USBD_STATUS_INPROG (0) and any non-zero USB status (e.g. STALL=0x04). */
bool iccoa_aoa_urb_status_is_ok(int io_rc, int st_rc, uint32_t status,
                                bool is_out, uint32_t req_len, uint32_t xlen);

/* Strict QNX libusbdi Bulk URB completion classifier (v1.2 P0-2):
 * handles io-usb CMP_ERR (0x02000000) bitwise masking (e.g. 0x06000000 TIMEOUT|CMP_ERR,
 * 0x0a000000 ABORTED|CMP_ERR) and gates accept_data strictly on USBD_STATUS_CMP && usb_st==0
 * so uninitialized io-usb slab actual_len values are NEVER pushed into rx_ring! */
typedef struct iccoa_urb_class {
    uint32_t urb_st;
    uint32_t usb_st;
    bool     is_cmp;
    bool     is_timeout;
    bool     is_aborted;
    bool     is_noanswer;
    bool     need_reset_pipe;
    bool     fatal;
    bool     accept_data;
} iccoa_urb_class_t;

void iccoa_qnx_urb_classify(int st_rc, uint32_t st, uint32_t xlen,
                            size_t buf_size, iccoa_urb_class_t *out);

/* Pure passive zero-intrusion Apple (0x05AC) physical USB presence tracker.
 * Deduplicates multi-interface insertions by (path, devno, generation) and removes
 * strictly by (path, devno, generation) without relying on removal callback vendor. */
typedef struct iccoa_apple_usb_entry {
    bool     active;
    uint8_t  path;
    uint8_t  devno;
    uint16_t generation;
    uint16_t pid;
} iccoa_apple_usb_entry_t;

typedef struct iccoa_apple_usb_tracker {
    iccoa_apple_usb_entry_t devs[ICCOA_USB_APPLE_MAX_DEVS];
    uint32_t                count;
} iccoa_apple_usb_tracker_t;

void iccoa_apple_usb_tracker_init(iccoa_apple_usb_tracker_t *tr);
bool iccoa_apple_usb_tracker_on_insert(iccoa_apple_usb_tracker_t *tr,
                                       uint8_t path, uint8_t devno, uint16_t generation,
                                       uint16_t pid, bool *out_presence_changed);
bool iccoa_apple_usb_tracker_on_remove(iccoa_apple_usb_tracker_t *tr,
                                       uint8_t path, uint8_t devno, uint16_t generation,
                                       uint16_t *out_pid, bool *out_presence_changed);
bool iccoa_apple_usb_tracker_has_any(const iccoa_apple_usb_tracker_t *tr);

/* ============================================================================
 * 2b. Portable Async AOA Probe & 5s Retry Scheduler (Host-Testable & QNX-Used)
 * ============================================================================ */

typedef struct iccoa_aoa_probe_dev_id {
    uint8_t  path;
    uint8_t  devno;
    uint16_t generation;
    uint32_t vendor;
    uint32_t device;
    uint32_t dclass;
    uint32_t subclass;
    uint32_t protocol;
    uint32_t config;
    uint32_t iface;
    uint32_t alternate;
} iccoa_aoa_probe_dev_id_t;

typedef enum iccoa_aoa_probe_result {
    ICCOA_AOA_PROBE_RES_SENT           = 0, /* 51/52/53 sent; keep slot for 5s retry until AOA/removal */
    ICCOA_AOA_PROBE_RES_RETRYABLE_ERR  = 1, /* attach/pipe/ctrl error; retry every 5s up to max_attempts */
    ICCOA_AOA_PROBE_RES_PERMANENT_SKIP = 2  /* pure UMASS / non-phone; cancel slot immediately */
} iccoa_aoa_probe_result_t;

typedef struct iccoa_aoa_probe_slot {
    bool                     active;
    bool                     in_progress;
    uint8_t                  path;
    uint8_t                  devno;
    uint16_t                 generation;
    uint16_t                 vid;
    uint16_t                 pid;
    uint64_t                 first_seen_ms;
    uint64_t                 next_attempt_ms;
    uint32_t                 attempts;
    uint32_t                 iface_count;
    iccoa_aoa_probe_dev_id_t ifaces[ICCOA_AOA_MAX_IFACES_PER_SLOT];
} iccoa_aoa_probe_slot_t;

typedef struct iccoa_aoa_probe_sched {
    iccoa_aoa_probe_slot_t slots[ICCOA_AOA_PROBE_MAX_SLOTS];
    uint32_t               initial_delay_ms;
    uint32_t               retry_interval_ms;
    uint32_t               max_attempts;
} iccoa_aoa_probe_sched_t;

void     iccoa_aoa_probe_schedule_init(iccoa_aoa_probe_sched_t *sched,
                                       uint32_t initial_delay_ms,
                                       uint32_t retry_interval_ms,
                                       uint32_t max_attempts);
int      iccoa_aoa_probe_schedule_enqueue(iccoa_aoa_probe_sched_t *sched,
                                          const iccoa_aoa_probe_dev_id_t *dev,
                                          uint64_t now_ms,
                                          bool *out_is_new);
bool     iccoa_aoa_probe_schedule_pop_due(iccoa_aoa_probe_sched_t *sched,
                                          uint64_t now_ms,
                                          iccoa_aoa_probe_slot_t *out_slot,
                                          size_t *out_slot_idx);
void     iccoa_aoa_probe_schedule_complete(iccoa_aoa_probe_sched_t *sched,
                                           uint8_t path, uint8_t devno, uint16_t generation,
                                           uint64_t now_ms,
                                           iccoa_aoa_probe_result_t result);
bool     iccoa_aoa_probe_schedule_cancel_device(iccoa_aoa_probe_sched_t *sched,
                                                uint8_t path, uint8_t devno, uint16_t generation);
uint32_t iccoa_aoa_probe_schedule_cancel_all(iccoa_aoa_probe_sched_t *sched);
bool     iccoa_aoa_probe_schedule_next_wait_ms(const iccoa_aoa_probe_sched_t *sched,
                                               uint64_t now_ms,
                                               uint32_t *out_wait_ms);
uint32_t iccoa_aoa_probe_schedule_pending_count(const iccoa_aoa_probe_sched_t *sched);
bool     iccoa_aoa_probe_schedule_is_active(const iccoa_aoa_probe_sched_t *sched,
                                            uint8_t path, uint8_t devno, uint16_t generation);

/* ============================================================================
 * 2c. Portable 2 MiB RX Ring Backpressure & 250ms 18D1:2D00 Debounce Helpers
 * ============================================================================ */

typedef struct iccoa_usb_rx_ring {
    uint8_t *buf;
    size_t   cap;
    size_t   head;
    size_t   tail;
    size_t   used;
    size_t   pause_free_threshold;
    uint64_t backpressure_pauses;
    uint64_t backpressure_resumes;
    uint64_t overflows;
} iccoa_usb_rx_ring_t;

int    iccoa_usb_rx_ring_init(iccoa_usb_rx_ring_t *r, size_t cap, size_t pause_free_threshold);
void   iccoa_usb_rx_ring_free(iccoa_usb_rx_ring_t *r);
void   iccoa_usb_rx_ring_reset(iccoa_usb_rx_ring_t *r);
size_t iccoa_usb_rx_ring_free_space(const iccoa_usb_rx_ring_t *r);
bool   iccoa_usb_rx_ring_should_pause(const iccoa_usb_rx_ring_t *r);
size_t iccoa_usb_rx_ring_push(iccoa_usb_rx_ring_t *r, const uint8_t *src, size_t len,
                              bool *out_overflowed);
size_t iccoa_usb_rx_ring_pop(iccoa_usb_rx_ring_t *r, uint8_t *dst, size_t max_len);

typedef struct iccoa_aoa_2d00_debounce {
    bool                     pending;
    iccoa_aoa_probe_dev_id_t dev;
    uint64_t                 insert_ms;
    uint64_t                 ready_ms;
    uint32_t                 debounce_ms;
    uint64_t                 dropped_count;
    uint64_t                 accepted_count;
} iccoa_aoa_2d00_debounce_t;

void iccoa_aoa_2d00_debounce_init(iccoa_aoa_2d00_debounce_t *db, uint32_t debounce_ms);
bool iccoa_aoa_2d00_debounce_needs_delay(uint16_t vid, uint16_t pid);
void iccoa_aoa_2d00_debounce_arm(iccoa_aoa_2d00_debounce_t *db,
                                 const iccoa_aoa_probe_dev_id_t *dev,
                                 uint64_t now_ms);
bool iccoa_aoa_2d00_debounce_on_remove(iccoa_aoa_2d00_debounce_t *db,
                                       uint8_t path, uint8_t devno, uint16_t generation);
bool iccoa_aoa_2d00_debounce_pop_ready(iccoa_aoa_2d00_debounce_t *db,
                                       uint64_t now_ms,
                                       iccoa_aoa_probe_dev_id_t *out_dev);
bool iccoa_aoa_2d00_debounce_next_wait_ms(const iccoa_aoa_2d00_debounce_t *db,
                                          uint64_t now_ms,
                                          uint32_t *out_wait_ms);
void iccoa_aoa_2d00_debounce_cancel_all(iccoa_aoa_2d00_debounce_t *db);

/* ============================================================================
 * 3. Injectable Bulk Transport Abstraction (QNX libusbdi OR Windows Memory Pipe)
 * ============================================================================ */

typedef struct iccoa_transport_ops {
    /* Blocking/timed Bulk IN read.
     * Returns >0 bytes read, 0 on timeout/would-block, <0 (ICCOA_ERR_*) on disconnect/fatal error. */
    int  (*read_bulk)(void *impl, uint8_t *buf, size_t max_len, uint32_t timeout_ms);

    /* Blocking/timed Bulk OUT write (writes all len bytes unless error/timeout).
     * Returns ICCOA_OK (0) on full write, <0 (ICCOA_ERR_*) on failure. */
    int  (*write_bulk)(void *impl, const uint8_t *data, size_t len, uint32_t timeout_ms);

    /* Optional: request USB device reset on 12s idle watchdog self-healing. */
    int  (*reset_device)(void *impl);

    /* Optional: query live connection state. */
    bool (*is_connected)(void *impl);

    /* Optional: close / detach active bulk session (keeps host watcher alive if applicable). */
    void (*close_session)(void *impl);
} iccoa_transport_ops_t;

typedef struct iccoa_transport {
    const iccoa_transport_ops_t *ops;
    void                        *impl;
} iccoa_transport_t;

/* ============================================================================
 * 4. Native QNX 6.6 USB AOA Host Controller (libusbdi.so.2)
 * ============================================================================ */

typedef struct iccoa_usb_aoa iccoa_usb_aoa_t;

typedef struct iccoa_usb_aoa_stats {
    uint64_t rx_urbs_completed;
    uint64_t rx_bytes;
    uint64_t rx_stalls_reset;
    uint64_t rx_errors;
    uint64_t rx_stale_xlen_dropped;
    uint64_t rx_backpressure_pauses;
    uint64_t rx_backpressure_resumes;
    uint64_t rx_ring_overflows;
    uint64_t tx_urbs_completed;
    uint64_t tx_bytes;
    uint64_t tx_stalls_reset;
    uint64_t tx_errors;
    uint64_t aoa_switches_sent;
    uint64_t aoa_probe_attempts;
    uint64_t aoa_probe_failures;
    uint64_t aoa_2d00_debounced_drops;
    uint64_t devices_skipped_umass;
    uint64_t device_resets;
    uint32_t apple_usb_count;
    uint32_t pending_probes;
    uint32_t next_probe_wait_ms;
    uint32_t pending_attempt_num;
    uint16_t pending_vid;
    uint16_t pending_pid;
    uint16_t last_probed_vid;
    uint16_t active_vid;
    uint16_t active_pid;
    uint8_t  active_iface;
    uint8_t  ep_in;
    uint8_t  ep_out;
    bool     connected;
} iccoa_usb_aoa_stats_t;

/* Callback fired OUTSIDE usb->lock whenever physical Apple (0x05AC) presence flips 0 <-> 1. */
typedef void (*iccoa_usb_apple_cb_t)(void *user, bool present);

/* Create / destroy QNX USB AOA host watcher.
 * On non-QNX platforms, returns a lightweight stub handle (use custom iccoa_transport_t in tests). */
iccoa_usb_aoa_t *iccoa_usb_aoa_create(const iccoa_config_t *cfg);
void             iccoa_usb_aoa_destroy(iccoa_usb_aoa_t *usb);

/* Register passive Apple (0x05AC) presence change callback (call before iccoa_usb_aoa_start). */
void iccoa_usb_aoa_set_apple_cb(iccoa_usb_aoa_t *usb, iccoa_usb_apple_cb_t cb, void *user);
bool iccoa_usb_aoa_has_apple_device(const iccoa_usb_aoa_t *usb);

/* Pre-AOA probed phone VID cache (30s TTL across 0xXXXX -> 0x18D1:2D0x re-enumeration). */
void     iccoa_usb_aoa_record_probed_vid(iccoa_usb_aoa_t *usb, uint16_t vid, uint64_t now_ms);
uint16_t iccoa_usb_aoa_get_last_probed_vid(const iccoa_usb_aoa_t *usb, uint64_t now_ms);

/* Start / stop listening on /dev/io-usb/io-usb for phone insertion & AOA re-enumeration. */
int  iccoa_usb_aoa_start(iccoa_usb_aoa_t *usb);
void iccoa_usb_aoa_stop(iccoa_usb_aoa_t *usb);

/* Wait until an AOA device (0x18D1:0x2D00/01/04/05) Interface 0 is attached and ready.
 * Returns ICCOA_OK when attached, ICCOA_ERR_TIMEOUT on timeout, ICCOA_ERR_IO if stopped. */
int  iccoa_usb_aoa_wait_connected(iccoa_usb_aoa_t *usb, uint32_t timeout_ms);

/* Obtain an iccoa_transport_t view backed by this QNX USB AOA instance. */
iccoa_transport_t iccoa_usb_aoa_as_transport(iccoa_usb_aoa_t *usb);

/* Run --probe-only mode: detect phone (0x04E8 etc., skip 0x08 SSD), execute AOA 51/52/53,
 * wait for 0x18D1:0x2D00/01/04/05, validate 0xFF/0xFF/0x00 interface & Bulk endpoints, log details. */
int  iccoa_usb_aoa_probe_only(const iccoa_config_t *cfg, uint32_t wait_timeout_ms);

void iccoa_usb_aoa_get_stats(const iccoa_usb_aoa_t *usb, iccoa_usb_aoa_stats_t *out);

/* ============================================================================
 * 5. ICCOA 8-Byte Frame Multiplexer + Ch1 CreateSocketMessage + Dynamic Port Routing
 * ============================================================================ */

typedef struct iccoa_mux_create_sock_msg {
    int32_t port;
    int32_t channel_id;
    uint8_t socket_type; /* 1=SERVER, 2=CLIENT, 3=CLOSE */
    uint8_t msg_type;    /* 1=UCarMsg, 2=Raw */
} iccoa_mux_create_sock_msg_t;

int iccoa_mux_pack_create_sock(uint8_t out[ICCOA_MUX_CREATE_SOCK_LEN],
                               const iccoa_mux_create_sock_msg_t *msg);
int iccoa_mux_unpack_create_sock(const uint8_t in[ICCOA_MUX_CREATE_SOCK_LEN],
                                 iccoa_mux_create_sock_msg_t *msg);

/* Callbacks invoked from multiplexer RX processing */
typedef void (*iccoa_mux_open_cb_t)(void *user, int32_t port, uint32_t channel_id, uint8_t msg_type);
typedef void (*iccoa_mux_deferred_cb_t)(void *user, int32_t port, uint8_t msg_type);
typedef void (*iccoa_mux_close_cb_t)(void *user, int32_t port, uint32_t channel_id);
typedef void (*iccoa_mux_data_cb_t)(void *user, int32_t port, uint32_t channel_id,
                                    const uint8_t *data, size_t len);
typedef void (*iccoa_mux_disconnect_cb_t)(void *user, int reason_err);

typedef struct iccoa_mux_callbacks {
    iccoa_mux_open_cb_t       on_channel_open;
    iccoa_mux_deferred_cb_t   on_channel_deferred;
    iccoa_mux_close_cb_t      on_channel_close;
    iccoa_mux_data_cb_t       on_channel_data;
    iccoa_mux_disconnect_cb_t on_disconnect;
    void                     *user;
} iccoa_mux_callbacks_t;

typedef struct iccoa_mux_stats {
    uint64_t frames_rx;
    uint64_t frames_tx;
    uint64_t bytes_rx;
    uint64_t bytes_tx;
    uint64_t padded_frames_rx;
    uint64_t padded_frames_tx;
    uint64_t ch1_msgs_rx;
    uint64_t ch1_msgs_tx;
    uint64_t unmapped_channel_drops;
    uint64_t watchdog_timeouts;
} iccoa_mux_stats_t;

typedef struct iccoa_mux iccoa_mux_t;

iccoa_mux_t *iccoa_mux_create(iccoa_transport_t transport,
                              const iccoa_mux_callbacks_t *cbs,
                              uint32_t idle_timeout_ms);
void         iccoa_mux_destroy(iccoa_mux_t *mux);

/* Reset dynamic channel routing table and watchdog timer (for new session). */
void iccoa_mux_reset(iccoa_mux_t *mux);

/* Request peer (phone) to open a logical channel for `port` via Ch1 (ch=-1, socket_type=SERVER(1)).
 * Peer will assign a dynamic channel_id and reply with socket_type=CLIENT(2). */
int  iccoa_mux_request_channel(iccoa_mux_t *mux, int32_t port, uint8_t msg_type);

/* Deferred activation gate for S26U early-advertised SERVER ports (7236 RTSP / 4321 UIBC):
 * holds sockType=CLIENT(2) reply until AUTH confirmed AND session marks control_ready
 * (after post-AUTH+CONTROL settling delay expires so late 7236/4321 announcements during
 * the delay window are also uniformly deferred). */
void iccoa_mux_set_auth_gate(iccoa_mux_t *mux, bool require_auth);
void iccoa_mux_set_auth_confirmed(iccoa_mux_t *mux, bool confirmed);
void iccoa_mux_set_control_ready(iccoa_mux_t *mux, bool ready);
void iccoa_mux_set_preauth_idle_timeout(iccoa_mux_t *mux, uint32_t preauth_timeout_ms);
uint32_t iccoa_mux_get_effective_idle_timeout(const iccoa_mux_t *mux);
bool iccoa_mux_is_port_deferred(iccoa_mux_t *mux, int32_t port);
int  iccoa_mux_activate_deferred_port(iccoa_mux_t *mux, int32_t port);
int  iccoa_mux_activate_all_deferred(iccoa_mux_t *mux);

/* Explicitly register/lookup dynamic port <-> channel_id mapping (100% port-driven, never hardcoded). */
int  iccoa_mux_bind_channel(iccoa_mux_t *mux, int32_t port, uint32_t channel_id, uint8_t msg_type);
uint32_t iccoa_mux_get_channel_for_port(iccoa_mux_t *mux, int32_t port);
int32_t  iccoa_mux_get_port_for_channel(iccoa_mux_t *mux, uint32_t channel_id);

/* Thread-safe raw frame send on specific channel_id (auto-pads <8B payload with 0x00 to 8B on wire). */
int  iccoa_mux_send_channel(iccoa_mux_t *mux, uint32_t channel_id, const uint8_t *data, size_t len);

/* Thread-safe send routed dynamically by logical port (e.g. ICCOA_PORT_CONTROL, ICCOA_PORT_UIBC). */
int  iccoa_mux_send_port(iccoa_mux_t *mux, int32_t port, const uint8_t *data, size_t len);

/* Read and dispatch exactly one frame (with timeout_ms).
 * Returns:
 *   1  = one frame read & dispatched
 *   0  = timeout (no data yet)
 *  <0  = fatal I/O / protocol error (on_disconnect invoked) */
int  iccoa_mux_poll_once(iccoa_mux_t *mux, uint32_t timeout_ms);

/* Check 12-second read idle watchdog; if expired, invokes transport->reset_device()
 * and returns ICCOA_ERR_TIMEOUT. Otherwise returns ICCOA_OK. */
int  iccoa_mux_check_watchdog(iccoa_mux_t *mux, uint64_t now_ms);

/* Start / stop dedicated background RX loop thread (priority 16 on QNX). */
int  iccoa_mux_start_rx_thread(iccoa_mux_t *mux);
void iccoa_mux_stop_rx_thread(iccoa_mux_t *mux);

uint64_t iccoa_mux_get_last_rx_ms(iccoa_mux_t *mux);
void     iccoa_mux_get_stats(iccoa_mux_t *mux, iccoa_mux_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_USB_AOA_H */
