/**
 * @file iccoa_ble_hci.h
 * @brief Native QNX 6.6 USB-HCI direct driver for Realtek RTL8761B (0BDA:8771)
 *        + Realtek EPATCH ROM firmware loader (btrtl)
 *        + Pure C11 BLE Peripheral & ATT/GATT UnionShare Server for ICCOA CarLink.
 *
 * Target Hardware:
 *   - ORICO BTA-508 / Realtek RTL8761BU (USB VID=0x0BDA, PID=0x8771/A725/877B/B85B)
 *   - USB Bluetooth Class 0xE0/0x01/0x01 Interface 0:
 *       EP0 Class Control OUT (rtype=0x20, req=0) : HCI Commands
 *       EP1 Interrupt IN (0x81)                   : HCI Events
 *       EP2 Bulk OUT (0x02) / Bulk IN (0x82)      : HCI ACL Data (L2CAP CID 0x0004 ATT)
 *   - Zero-intrusion USB filter: strictly matches ONLY whitelisted Realtek BT dongles;
 *     NEVER attaches Apple (0x05AC), Huawei/Honor (0x12D1/0x339B), or Android phones!
 *
 * ICCOA Wireless Protocol Alignment (S26U 3.2.00.38 + Xiaomi/OPPO/vivo):
 *   - BLE ADV     : Flags 0x06 + UUID16 0xFCFB + SvcData 0x0001 (16B incl. int8 rssiThreshold)
 *   - BLE ScanRsp : SvcData 0x0002 (16B NUL-padded UTF-8 car name) + TxPower 0x0A
 *   - GATT Service: UnionShare 2abcc850-9935-4f8a-ba84-123456789100
 *       Write  : 2abcc850-9935-4f8a-ba84-123456789101 (Client Info JSON)
 *       Notify : 2abcc850-9935-4f8a-ba84-123456789102 (Server Info JSON; "port" is String!)
 *       CCCD   : 0x2902 (accepted for Xiaomi/OPPO/vivo, NEVER required for Samsung!)
 */
#ifndef ICCOA_BLE_HCI_H
#define ICCOA_BLE_HCI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. USB Bluetooth Dongle & Realtek EPATCH Constants
 * ============================================================================ */

#define ICCOA_BLE_USB_STACK_PATH         "/dev/io-usb/io-usb"
#define ICCOA_BLE_USB_VID_REALTEK        0x0BDAu
#define ICCOA_BLE_USB_PID_RTL8761B_8771  0x8771u
#define ICCOA_BLE_USB_PID_RTL8761B_A725  0xA725u
#define ICCOA_BLE_USB_PID_RTL8761B_877B  0x877Bu
#define ICCOA_BLE_USB_PID_RTL8761B_B85B  0xB85Bu

#define ICCOA_BLE_USB_CLASS_WIRELESS     0xE0u
#define ICCOA_BLE_USB_SUBCLASS_RF        0x01u
#define ICCOA_BLE_USB_PROTO_BT           0x01u

/* Realtek RTL8761B LMP & HCI Vendor Opcodes */
#define ICCOA_RTL_MANUFACTURER_ID        0x005Du
#define ICCOA_RTL_LMP_SUBVER_8761_ROM    0x8761u
#define ICCOA_RTL_LMP_SUBVER_8761_PATCH  0x64CDu
#define ICCOA_RTL_HCI_OP_DOWNLOAD        0xFC20u
#define ICCOA_RTL_HCI_OP_READ_ROM_VER    0xFC6Du
#define ICCOA_RTL_FRAG_LEN               252u
#define ICCOA_RTL_EPATCH_EXT_SIG_LE32    0x77FD0451u

/* Standard HCI Command Opcodes */
#define ICCOA_HCI_OP_DISCONNECT          0x0406u
#define ICCOA_HCI_OP_SET_EVENT_MASK      0x0C01u
#define ICCOA_HCI_OP_RESET               0x0C03u
#define ICCOA_HCI_OP_WRITE_LE_HOST_SUPP  0x0C6Du
#define ICCOA_HCI_OP_READ_LOCAL_VER      0x1001u
#define ICCOA_HCI_OP_READ_BUFFER_SIZE    0x1005u
#define ICCOA_HCI_OP_READ_BD_ADDR        0x1009u
#define ICCOA_HCI_OP_LE_SET_EVENT_MASK   0x2001u
#define ICCOA_HCI_OP_LE_READ_BUF_SIZE    0x2002u
#define ICCOA_HCI_OP_LE_SET_ADV_PARAMS   0x2006u
#define ICCOA_HCI_OP_LE_READ_ADV_TXPWR   0x2007u
#define ICCOA_HCI_OP_LE_SET_ADV_DATA     0x2008u
#define ICCOA_HCI_OP_LE_SET_SCAN_RSP     0x2009u
#define ICCOA_HCI_OP_LE_SET_ADV_ENABLE   0x200Au
#define ICCOA_HCI_OP_LE_WRITE_SUG_DEF_DL 0x2024u

/* Standard HCI Event Codes */
#define ICCOA_HCI_EVT_DISCONN_COMPLETE   0x05u
#define ICCOA_HCI_EVT_CMD_COMPLETE       0x0Eu
#define ICCOA_HCI_EVT_CMD_STATUS         0x0Fu
#define ICCOA_HCI_EVT_HARDWARE_ERROR     0x10u
#define ICCOA_HCI_EVT_NUM_COMP_PKTS      0x13u
#define ICCOA_HCI_EVT_DATA_BUF_OVERFLOW  0x1Au
#define ICCOA_HCI_EVT_LE_META            0x3Eu

#define ICCOA_HCI_LE_SUBEVT_CONN_COMP     0x01u
#define ICCOA_HCI_LE_SUBEVT_CONN_UPDATE   0x03u
#define ICCOA_HCI_LE_SUBEVT_DATA_LEN_CHG  0x07u
#define ICCOA_HCI_LE_SUBEVT_ENH_CONN_COMP 0x0Au

/* L2CAP Fixed Channels & ATT Opcodes */
#define ICCOA_L2CAP_CID_ATT              0x0004u
#define ICCOA_L2CAP_CID_LE_SIG           0x0005u
#define ICCOA_L2CAP_CID_SMP              0x0006u

#define ICCOA_ATT_OP_ERROR_RSP           0x01u
#define ICCOA_ATT_OP_EXCHANGE_MTU_REQ    0x02u
#define ICCOA_ATT_OP_EXCHANGE_MTU_RSP    0x03u
#define ICCOA_ATT_OP_FIND_INFO_REQ       0x04u
#define ICCOA_ATT_OP_FIND_INFO_RSP       0x05u
#define ICCOA_ATT_OP_FIND_BY_TYPE_REQ    0x06u
#define ICCOA_ATT_OP_FIND_BY_TYPE_RSP    0x07u
#define ICCOA_ATT_OP_READ_BY_TYPE_REQ    0x08u
#define ICCOA_ATT_OP_READ_BY_TYPE_RSP    0x09u
#define ICCOA_ATT_OP_READ_REQ            0x0Au
#define ICCOA_ATT_OP_READ_RSP            0x0Bu
#define ICCOA_ATT_OP_READ_BLOB_REQ       0x0Cu
#define ICCOA_ATT_OP_READ_BLOB_RSP       0x0Du
#define ICCOA_ATT_OP_READ_BY_GRP_REQ     0x10u
#define ICCOA_ATT_OP_READ_BY_GRP_RSP     0x11u
#define ICCOA_ATT_OP_WRITE_REQ           0x12u
#define ICCOA_ATT_OP_WRITE_RSP           0x13u
#define ICCOA_ATT_OP_PREP_WRITE_REQ      0x16u
#define ICCOA_ATT_OP_PREP_WRITE_RSP      0x17u
#define ICCOA_ATT_OP_EXEC_WRITE_REQ      0x18u
#define ICCOA_ATT_OP_EXEC_WRITE_RSP      0x19u
#define ICCOA_ATT_OP_HANDLE_VAL_NTF      0x1Bu
#define ICCOA_ATT_OP_WRITE_CMD           0x52u

/* ICCOA BLE Protocol Constants */
#define ICCOA_BLE_ADV_UUID_ICCOA         0xFCFBu
#define ICCOA_BLE_ADV_UUID_SVC_DATA_1    0x0001u
#define ICCOA_BLE_ADV_UUID_SVC_DATA_2    0x0002u
#define ICCOA_BLE_WIFI_TYPE_P2P          1001
#define ICCOA_BLE_WIFI_TYPE_SOFTAP       1002
#define ICCOA_BLE_DEFAULT_RSSI_THRESHOLD (-60)
#define ICCOA_BLE_ATT_DEFAULT_MTU        23u
#define ICCOA_BLE_ATT_MAX_MTU            512u
#define ICCOA_BLE_MAX_L2CAP_PDU          1024u
#define ICCOA_BLE_MAX_JSON_LEN           1024u
#define ICCOA_BLE_MAX_TRUSTED_IDS        16u
#define ICCOA_BLE_TRUSTED_ID_MAX_LEN     64u
#define ICCOA_BLE_ACL_DEFAULT_MAX_PKTS   4u
#define ICCOA_BLE_LE_ACL_TX_WINDOW       2u
#define ICCOA_BLE_ACL_FLOW_WAIT_MAX_MS   1500u

/* Shared BT Hub Client Constants (v2.0.1 single-dongle HiCar + ICCOA coexistence) */
#define ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE  "/tmp/touareg_bt_hub.port"
#define ICCOA_BLE_BT_HUB_DEFAULT_PORT       50441u
#define ICCOA_BLE_BT_HUB_DEFAULT_REPLY_PORT 50442u
#define ICCOA_BLE_BT_HUB_TTL_SEC            8u
#define ICCOA_BLE_BT_HUB_SYNC_INTERVAL_MS   3000u
#define ICCOA_BLE_BT_HUB_PROBE_INTERVAL_MS  250u

/* Exposed GATT Attribute Handles */
#define ICCOA_BLE_HDL_GAP_SVC            0x0001u
#define ICCOA_BLE_HDL_GAP_NAME_DECL      0x0002u
#define ICCOA_BLE_HDL_GAP_NAME_VAL       0x0003u
#define ICCOA_BLE_HDL_GAP_APPEAR_DECL    0x0004u
#define ICCOA_BLE_HDL_GAP_APPEAR_VAL     0x0005u
#define ICCOA_BLE_HDL_GATT_SVC           0x0006u
#define ICCOA_BLE_HDL_GATT_SC_DECL       0x0007u
#define ICCOA_BLE_HDL_GATT_SC_VAL        0x0008u
#define ICCOA_BLE_HDL_GATT_SC_CCCD       0x0009u
#define ICCOA_BLE_HDL_UNION_SVC          0x000Au
#define ICCOA_BLE_HDL_UNION_RX_DECL      0x000Bu
#define ICCOA_BLE_HDL_UNION_RX_VAL       0x000Cu  /* ...9101 Client Info Write */
#define ICCOA_BLE_HDL_UNION_TX_DECL      0x000Du
#define ICCOA_BLE_HDL_UNION_TX_VAL       0x000Eu  /* ...9102 Server Info Notify */
#define ICCOA_BLE_HDL_UNION_TX_CCCD      0x000Fu  /* 0x2902 CCCD */

/* ============================================================================
 * 2. Pure Helpers: USB Dongle Filter, EPATCH Parser & ADV/JSON Builders
 * ============================================================================ */

/* Strict Realtek RTL8761B USB dongle whitelist (NEVER touches phones/Apple/HiCar!). */
bool iccoa_ble_usb_is_supported_dongle(uint16_t vid, uint16_t pid);

/* Matches USB Bluetooth HCI Primary Controller interface (0xE0 / 0x01 / 0x01). */
bool iccoa_ble_usb_is_bt_hci_interface(uint8_t cls, uint8_t sub, uint8_t proto);

/* Convert 2.4GHz / 5GHz Wi-Fi channel number (e.g. 36->5180, 149->5745) to MHz. */
uint16_t iccoa_ble_wifi_channel_to_freq(uint16_t channel);

/* Portable QNX libusbdi URB status bitmasks (mirrored from <sys/usbdi.h> for host tests) */
#define ICCOA_BLE_USBD_URB_STATUS_MASK     0xFF000000u
#define ICCOA_BLE_USBD_USB_STATUS_MASK     0x00FFFFFFu
#define ICCOA_BLE_USBD_STATUS_INPROG       0x00000000u
#define ICCOA_BLE_USBD_STATUS_CMP          0x01000000u
#define ICCOA_BLE_USBD_STATUS_CMP_ERR      0x02000000u
#define ICCOA_BLE_USBD_STATUS_TIMEOUT      0x04000000u
#define ICCOA_BLE_USBD_STATUS_ABORTED      0x08000000u
#define ICCOA_BLE_USBD_STATUS_STALL        0x00000004u
#define ICCOA_BLE_USBD_STATUS_DEV_NOANSWER 0x00000005u

/* Classify QNX libusbdi Bulk OUT async URB completion result (pure & host-testable).
 * Maps strict completion (done && !still_in_flight && st_rc==0 && CMP && usb_st==0 && xfer_len==req_len)
 * to ICCOA_OK, DEV_NOANSWER / !attached / closing to ICCOA_ERR_USB_UNPLUGGED,
 * TIMEOUT / guard timeout to ICCOA_ERR_TIMEOUT, and all other failures to ICCOA_ERR_IO. */
int iccoa_ble_qnx_acl_tx_classify(bool done, bool still_in_flight,
                                  bool attached, bool closing,
                                  bool guard_timed_out,
                                  int st_rc, uint32_t status,
                                  uint32_t xfer_len, size_t req_len,
                                  bool *out_is_stall,
                                  bool *out_is_unplugged);

/* Parsed Realtek EPATCH selection result */
typedef struct iccoa_rtl_epatch_info {
    uint32_t fw_version;
    uint16_t num_patches;
    uint16_t selected_chip_id;
    uint16_t patch_len;
    uint32_t patch_offset;
    uint8_t  project_id;
    bool     has_project_id;
} iccoa_rtl_epatch_info_t;

/* Validate Realtek EPATCH header/tail (0x77FD0451) and select chip_id == rom_ver + 1. */
int iccoa_rtl_epatch_select_patch(const uint8_t *fw, size_t fw_len,
                                  uint8_t rom_ver,
                                  iccoa_rtl_epatch_info_t *out);

/* Build final RAM download buffer: selected patch (with last 4 bytes replaced by fw_version LE32)
 * + optional config bytes appended. Caller frees *out_buf with free(). */
int iccoa_rtl_epatch_build_payload(const uint8_t *fw, size_t fw_len,
                                   uint8_t rom_ver,
                                   const uint8_t *cfg, size_t cfg_len,
                                   uint8_t **out_buf, size_t *out_len,
                                   uint32_t *out_fw_ver);

/* Wi-Fi SoftAP credentials advertised via UnionShare ...9102 Notification */
typedef struct iccoa_ble_wifi_creds {
    char     car_name[32];  /* Display name in ScanRsp 0x0002 & JSON "name" */
    char     ssid[64];      /* SoftAP SSID */
    char     psk[64];       /* WPA2-PSK passphrase */
    char     bssid[24];     /* SoftAP BSSID MAC ("aa:bb:cc:dd:ee:ff") */
    char     ip[32];        /* Optional car gateway IP (e.g. "10.174.189.1") */
    uint16_t port;          /* AUTH TCP port (default 57209; JSON "port" is String!) */
    uint16_t channel;       /* Wi-Fi channel (e.g. 149); used if freq_mhz == 0 */
    uint16_t freq_mhz;      /* Frequency in MHz (e.g. 5745); overrides channel if >0 */
    int32_t  wifi_type;     /* 1002 = SoftAP STA (default), 1001 = Wi-Fi Direct P2P */
    char     wifi_pin[16];  /* 6-digit numeric wireless pairing PIN (default "123456") */
} iccoa_ble_wifi_creds_t;

/* Parsed Client Info JSON written by phone to UnionShare ...9101 */
typedef struct iccoa_ble_client_info {
    char    id[64];
    char    model[64];
    char    name[64];
    char    pin_or_auth[512];
    int32_t band;           /* 1 = 5GHz supported, 0 = 2.4GHz only */
    char    mac[32];
    int32_t type;           /* 1002 or 1001 */
    bool    cccd_written;   /* false for Samsung S26U, true for Xiaomi/OPPO/vivo */
} iccoa_ble_client_info_t;

/* Full BLE HCI & ICCOA Advertising configuration */
typedef struct iccoa_ble_hci_config {
    uint8_t  proto_major;          /* Default 1 (version "1.5") */
    uint8_t  proto_minor;          /* Default 5 */
    uint8_t  car_id[6];            /* Canonical MSB-first 6B ID / OEM classic BT MAC */
    bool     has_car_id_override;  /* If false, falls back to dongle BD_ADDR (MSB-first) */
    uint8_t  vendor_id[2];         /* Default 0x00, 0x00 ("0000") */
    uint8_t  product_id[2];        /* Default 0x00, 0x00 ("0000" -> model_id "00000000") */
    uint8_t  vendor_data[2];       /* Default 0x00, 0x00 ("0000") */
    int8_t   rssi_threshold;       /* Default -60 dBm (near-field gate in 0x0001[15]) */
    bool     use_target_phone_hash;/* Default false (16B open broadcast) */
    uint16_t target_phone_hash;    /* Optional [16..17] BE directed reconnect hash */
    uint16_t adv_interval_min;     /* Units of 0.625ms (default 0x00A0 = 100ms) */
    uint16_t adv_interval_max;     /* Units of 0.625ms (default 0x0140 = 200ms) */
    bool     start_paused;         /* Start with advertising disabled */
    uint32_t cmd_timeout_ms;       /* HCI command timeout (default 2000ms) */
    char     fw_override_path[256];/* Default /mnt/app/eso/bin/apps/touareg_iccoa/rtl8761b_fw.bin */
    char     cfg_override_path[256];/* Default /mnt/app/eso/bin/apps/touareg_iccoa/rtl8761b_config.bin */
    /* Shared BT Hub client settings (v2.0.1 single-dongle HiCar+ICCOA coexistence) */
    char     hub_port_file[256];   /* Default /tmp/touareg_bt_hub.port; empty "" disables Hub mode */
    uint32_t hub_ttl_sec;          /* Heartbeat freshness window in seconds (default 8s) */
    uint32_t hub_sync_interval_ms; /* Periodic iccoa_sync interval in ms (default 3000ms) */
    uint16_t hub_reply_port;       /* Local UDP bind port (default 50442; 0 = ephemeral fallback) */
    iccoa_ble_wifi_creds_t wifi;
} iccoa_ble_hci_config_t;

typedef enum iccoa_ble_mode {
    ICCOA_BLE_MODE_NONE       = 0,
    ICCOA_BLE_MODE_DIRECT_USB = 1,
    ICCOA_BLE_MODE_BT_HUB     = 2
} iccoa_ble_mode_t;

typedef struct iccoa_ble_hub_info {
    bool     alive;
    uint16_t port;
    int64_t  pid;
    uint64_t ts_epoch_sec;
    bool     has_bt_mac;
    char     bt_mac[18];      /* Canonical lowercase "aa:bb:cc:dd:ee:ff" */
    uint8_t  bt_mac_lsb[6];   /* HCI BD_ADDR LSB-first order */
} iccoa_ble_hub_info_t;

void iccoa_ble_hci_config_init_defaults(iccoa_ble_hci_config_t *cfg);

/* Probe shared BT Hub heartbeat file (/tmp/touareg_bt_hub.port).
 * Pass now_epoch_sec == 0 to use wall-clock time; ttl_sec == 0 for default 8s.
 * Returns true iff valid port & ts are present and Hub heartbeat is fresh (<= ttl_sec). */
bool iccoa_ble_hub_probe(const char *port_file,
                         uint64_t now_epoch_sec,
                         uint32_t ttl_sec,
                         iccoa_ble_hub_info_t *out);

/* Pure JSON serializer for BT Hub UDP iccoa_sync command (returns len > 0 or < 0 ICCOA_ERR_*). */
int  iccoa_ble_hub_build_sync_json(const iccoa_ble_wifi_creds_t *creds,
                                   const uint8_t car_id_6b[6],
                                   bool has_car_id,
                                   uint16_t reply_port,
                                   bool active,
                                   bool paused,
                                   char *out_json,
                                   size_t out_cap);

int  iccoa_ble_hub_build_sync_json_ex(const iccoa_ble_wifi_creds_t *creds,
                                      const uint8_t car_id_6b[6],
                                      bool has_car_id,
                                      uint16_t reply_port,
                                      bool active,
                                      bool paused,
                                      const char *const *trusted_ids,
                                      size_t trusted_count,
                                      char *out_json,
                                      size_t out_cap);

/* Pure JSON parser for BT Hub UDP reply events ("ack" / "client_info"). */
int  iccoa_ble_hub_parse_event_json(const char *json,
                                    size_t json_len,
                                    char *out_evt, size_t out_evt_cap,
                                    bool *out_ok,
                                    bool *out_ready,
                                    char *out_bt_mac, size_t out_bt_mac_cap,
                                    char *out_pin, size_t out_pin_cap,
                                    char *out_peer_bt_mac, size_t out_peer_bt_mac_cap,
                                    char *out_client_json, size_t out_client_json_cap);

/* Pure ICCOA 0xFCFB ADV Data (<=31B) & ScanRsp Data (<=31B) builders */
int iccoa_ble_build_adv_data(const iccoa_ble_hci_config_t *cfg,
                             const uint8_t car_id_6b[6],
                             uint8_t serial,
                             uint8_t out_data[31],
                             uint8_t *out_len);

int iccoa_ble_build_scan_rsp_data(const char *car_name,
                                  int8_t tx_power_dbm,
                                  uint8_t out_data[31],
                                  uint8_t *out_len);

/* Pure UnionShare ...9102 Server Info JSON serializer ("port" strictly quoted String!).
 * Returns written length (>0) on success, or <0 ICCOA_ERR_*. */
int iccoa_ble_build_server_info_json(const iccoa_ble_wifi_creds_t *creds,
                                     char *out_json,
                                     size_t out_cap);

/* Pure UnionShare ...9101 Client Info JSON parser (handles escaped JSON strings). */
int iccoa_ble_parse_client_info_json(const char *json,
                                     size_t json_len,
                                     iccoa_ble_client_info_t *out);

/* Verify UnionShare ...9101 pinCodeOrAuthentication:
 * allows paired-device {...} auth JSON or exact 6-digit expected_pin (default "123456"). */
bool iccoa_ble_verify_client_pin(const char *pin_or_auth, const char *expected_pin);

/* Extended verification supporting v2.0.7 trusted-peer PIN-less reconnect:
 *   - Non-empty pin_or_auth: strictly validates 6-digit expected_pin or {...} auth JSON
 *     (wrong PIN is ALWAYS rejected, even for trusted peers!).
 *   - Empty pin_or_auth (rx_len == 0, e.g. S26U reconnect omitting pinCodeOrAuthentication):
 *     accepted ONLY when client_id exactly matches an entry in trusted_ids[]. */
bool iccoa_ble_verify_client_pin_ex(const char *pin_or_auth,
                                    const char *expected_pin,
                                    const char *client_id,
                                    const char *const *trusted_ids,
                                    size_t trusted_count,
                                    bool *out_trusted_reconnect);

/* v2.0.17 (Issue #2): Match vivo OriginOS 6 wireless Jovi InCar push-PIN flow where
 * the phone sends name="ConTest_<hex>" plus a phone-generated 6-char alphanumeric
 * confirmation code (rx_len=6) on BLE ...9101 with NO PIN input box on the phone. */
bool iccoa_ble_is_vivo_push_pin_flow(const iccoa_ble_client_info_t *cinfo);

/* Parsed entry from HCI Number_Of_Completed_Packets (0x13) event. */
typedef struct iccoa_hci_ncp_entry {
    uint16_t handle;
    uint16_t completed;
} iccoa_hci_ncp_entry_t;

/* Pure parser for HCI Number_Of_Completed_Packets (0x13) strictly following
 * Bluetooth Core Spec Vol 2 Part E §7.7.19 non-interleaved layout:
 *   params[0] = Number_of_Handles (N), plen >= 1 + 4*N
 *   handles[i] at params[1 + 2*i] (& 0x0FFF), counts[i] at params[1 + 2*N + 2*i].
 * `evt` points to full HCI event bytes (evt[0]=0x13, evt[1]=plen, evt[2..]=params).
 * Returns N (>=0) on success, or <0 (ICCOA_ERR_*) if malformed/truncated. */
int iccoa_hci_parse_num_comp_pkts(const uint8_t *evt, size_t evt_len,
                                  iccoa_hci_ncp_entry_t *out_entries,
                                  size_t max_entries);

/* ============================================================================
 * 3. Injectable HCI Transport Abstraction & Native QNX libusbdi.so.2 Backend
 * ============================================================================ */

#define ICCOA_HCI_POLL_EVT  0x01
#define ICCOA_HCI_POLL_ACL  0x02

typedef struct iccoa_hci_transport_ops {
    /* Send HCI Command (opcode[2 LE] + param_len[1] + params[param_len]).
     * On USB BT: EP0 Class Control OUT (rtype=0x20, req=0, val=0, idx=0). */
    int  (*send_cmd)(void *impl, const uint8_t *cmd, size_t len, uint32_t timeout_ms);

    /* Receive one complete HCI Event (evt_code[1] + param_len[1] + params[param_len]).
     * Returns >0 bytes, 0 on timeout, <0 (ICCOA_ERR_*) on fatal error/disconnect. */
    int  (*recv_evt)(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms);

    /* Send one HCI ACL Data packet (handle_flags[2 LE] + data_len[2 LE] + payload).
     * On USB BT: EP2 Bulk OUT (0x02). */
    int  (*send_acl)(void *impl, const uint8_t *acl, size_t len, uint32_t timeout_ms);

    /* Receive one complete HCI ACL Data packet.
     * Returns >0 bytes, 0 on timeout, <0 (ICCOA_ERR_*) on fatal error/disconnect. */
    int  (*recv_acl)(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms);

    /* Optional: check whether underlying controller/USB dongle is attached & ready. */
    bool (*is_ready)(void *impl);

    /* Optional: wait for EVT and/or ACL readiness; returns ICCOA_HCI_POLL_* mask, 0 timeout, <0 err. */
    int  (*poll_rx)(void *impl, uint32_t timeout_ms);

    /* Optional v2.0.1 lifecycle hooks for zero-conflict Direct USB <-> BT Hub switching:
     *   acquire(): start / attach direct USB transport when entering standalone Direct USB mode
     *   release(): cleanly detach & stop direct USB transport when yielding to BT Hub */
    int  (*acquire)(void *impl);
    void (*release)(void *impl);
} iccoa_hci_transport_ops_t;

typedef struct iccoa_hci_transport {
    const iccoa_hci_transport_ops_t *ops;
    void                            *impl;
} iccoa_hci_transport_t;

/* Native QNX 6.6 USB-HCI driver over /lib/libusbdi.so.2 (/dev/io-usb/io-usb).
 * On non-QNX host platforms, creates a lightweight stub (inject mock transport for tests). */
typedef struct iccoa_ble_usb iccoa_ble_usb_t;

iccoa_ble_usb_t     *iccoa_ble_usb_create(void);
void                 iccoa_ble_usb_destroy(iccoa_ble_usb_t *usb);
void                 iccoa_ble_usb_set_hub_port_file(iccoa_ble_usb_t *usb,
                                                     const char *port_file,
                                                     uint32_t ttl_sec);
int                  iccoa_ble_usb_start(iccoa_ble_usb_t *usb);
void                 iccoa_ble_usb_stop(iccoa_ble_usb_t *usb);
bool                 iccoa_ble_usb_is_ready(const iccoa_ble_usb_t *usb);
int                  iccoa_ble_usb_wait_ready(iccoa_ble_usb_t *usb, uint32_t timeout_ms);
iccoa_hci_transport_t iccoa_ble_usb_as_transport(iccoa_ble_usb_t *usb);

/* ============================================================================
 * 4. BLE HCI + Realtek btrtl + ATT/GATT UnionShare Engine
 * ============================================================================ */

typedef void (*iccoa_ble_client_info_cb_t)(void *user,
                                           const iccoa_ble_client_info_t *client,
                                           const char *raw_json,
                                           size_t raw_len);

typedef void (*iccoa_ble_notify_sent_cb_t)(void *user,
                                           const iccoa_ble_client_info_t *client,
                                           const char *server_json,
                                           size_t json_len);

typedef void (*iccoa_ble_conn_cb_t)(void *user,
                                    uint16_t conn_handle,
                                    uint8_t peer_addr_type,
                                    const uint8_t peer_addr_lsb[6]);

typedef void (*iccoa_ble_disc_cb_t)(void *user,
                                    uint16_t conn_handle,
                                    uint8_t reason);

typedef struct iccoa_ble_hci_callbacks {
    iccoa_ble_client_info_cb_t on_client_info;
    iccoa_ble_notify_sent_cb_t on_notify_sent;
    iccoa_ble_conn_cb_t        on_ble_connected;
    iccoa_ble_disc_cb_t        on_ble_disconnected;
    void                      *user;
} iccoa_ble_hci_callbacks_t;

typedef struct iccoa_ble_hci_stats {
    bool     initialized;
    bool     fw_patched_this_boot;
    bool     fw_used_external_file;
    bool     adv_enabled;
    bool     adv_paused;
    bool     connected;
    uint16_t conn_handle;
    uint16_t att_mtu;
    uint16_t controller_acl_mtu;
    uint16_t le_acl_max_pkts;
    uint16_t le_acl_tx_window;
    uint16_t br_acl_mtu;
    uint16_t br_acl_max_pkts;
    uint32_t le_acl_inflight;
    uint16_t lmp_subver_initial;
    uint16_t lmp_subver_active;
    uint16_t manufacturer;
    uint8_t  rom_version;
    uint8_t  bd_addr_lsb[6];
    uint8_t  active_car_id[6];
    uint8_t  adv_serial;
    int8_t   adv_tx_power_dbm;
    uint32_t fw_frags_sent;
    uint64_t hci_cmds_sent;
    uint64_t hci_evts_rx;
    uint64_t acl_pkts_rx;
    uint64_t acl_pkts_tx;
    uint64_t acl_ncp_evts_rx;
    uint64_t acl_ncp_pkts_comp;
    uint64_t acl_flow_waits;
    uint64_t data_buf_overflows;
    uint64_t dle_events_rx;
    uint64_t conn_update_events_rx;
    uint64_t union_notifies_acked;
    uint64_t att_reqs_rx;
    uint64_t client_writes_rx;
    uint64_t server_notifies_tx;
    uint64_t server_notifies_fail;
    uint64_t pin_rejects;
    uint64_t ble_connects;
    uint64_t ble_disconnects;
    uint16_t union_cccd;

    /* Shared BT Hub proxy telemetry (v2.0.1) */
    iccoa_ble_mode_t active_mode;
    bool     hub_mode_active;
    bool     hub_ready;
    uint16_t hub_port;
    uint16_t hub_reply_port;
    uint64_t hub_syncs_tx;
    uint64_t hub_acks_rx;
    uint64_t hub_client_infos_rx;
    uint64_t hub_unregisters_tx;
    uint32_t mode_switches;
} iccoa_ble_hci_stats_t;

typedef struct iccoa_ble_hci iccoa_ble_hci_t;

/* Create/destroy engine with an injectable HCI transport (QNX libusbdi or host mock). */
iccoa_ble_hci_t *iccoa_ble_hci_create(iccoa_hci_transport_t transport,
                                      const iccoa_ble_hci_config_t *cfg,
                                      const iccoa_ble_hci_callbacks_t *cbs);
void             iccoa_ble_hci_destroy(iccoa_ble_hci_t *ctx);

/* Synchronous controller bring-up:
 *   HCI_Reset -> Read_Local_Version -> (if 0x8761: Read_ROM_Ver + EPATCH 0xFC20 download + verify)
 *   -> Read_BD_ADDR -> Event masks -> Read buffer sizes -> Set Adv/ScanRsp -> Enable Adv (unless paused). */
int  iccoa_ble_hci_init(iccoa_ble_hci_t *ctx);

/* Process one pending HCI Event or ACL/ATT packet (timeout_ms wait).
 * Returns: 1 = handled packet, 0 = timeout/idle, <0 = transport error/disconnect. */
int  iccoa_ble_hci_poll_once(iccoa_ble_hci_t *ctx, uint32_t timeout_ms);

/* Optional background event-loop thread (auto-initializes when transport becomes ready). */
int  iccoa_ble_hci_start(iccoa_ble_hci_t *ctx);
void iccoa_ble_hci_stop(iccoa_ble_hci_t *ctx);

/* Hot-update SoftAP Wi-Fi credentials (ssid/psk/bssid/ip/port/channel/car_name).
 * Increments ADV serial and refreshes ADV + ScanRsp immediately if advertising. */
int  iccoa_ble_hci_update_wifi_creds(iccoa_ble_hci_t *ctx,
                                     const iccoa_ble_wifi_creds_t *creds);

/* Override broadcast 6-byte car_id (e.g. OEM MIB3 classic BT MAC for S26U popup + HFP). */
int  iccoa_ble_hci_set_car_id(iccoa_ble_hci_t *ctx, const uint8_t car_id_6b[6]);

/* Update trusted paired phone device_id list (from peers.bin, max 16 IDs).
 * Stored locally for Direct USB mode AND synced immediately to BT Hub (:50441)
 * inside iccoa_sync JSON ("trusted_ids":[...]) when Hub mode is active. */
int  iccoa_ble_hci_set_trusted_ids(iccoa_ble_hci_t *ctx,
                                   const char *const *ids,
                                   size_t count);

/* Pause or resume BLE advertising (immediately emits LE_Set_Adv_Enable(0) when paused).
 * Use when yielding to CarPlay/HiCar or entering sleep/standby. */
int  iccoa_ble_hci_set_adv_paused(iccoa_ble_hci_t *ctx, bool paused);

/* Ignition-off / daemon exit hard protection:
 * stops worker thread, disconnects active BLE link, sends LE_Set_Adv_Enable(0),
 * and issues HCI_Reset (0x0C03) to guarantee RF silence even under USB standby power. */
int  iccoa_ble_hci_shutdown(iccoa_ble_hci_t *ctx);

/* Query live diagnostics & BD_ADDR */
void iccoa_ble_hci_get_stats(const iccoa_ble_hci_t *ctx, iccoa_ble_hci_stats_t *out);
bool iccoa_ble_hci_get_bd_addr(const iccoa_ble_hci_t *ctx,
                               uint8_t out_bd_addr_lsb[6],
                               char out_str[18]);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_BLE_HCI_H */
