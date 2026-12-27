/**
 * @file test_ble_hci.c
 * @brief Host C11 verification suite for iccoa_ble_hci (Realtek RTL8761B USB-HCI +
 *        EPATCH 0xFC20 download + ICCOA 0xFCFB ADV/ScanRsp + L2CAP/ATT/GATT UnionShare).
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef CRITICAL_SECTION mock_mutex_t;
typedef SOCKET test_sock_t;
#define TEST_INVALID_SOCK INVALID_SOCKET
static inline void mock_lock_init(mock_mutex_t *mu)    { InitializeCriticalSection(mu); }
static inline void mock_lock_destroy(mock_mutex_t *mu) { DeleteCriticalSection(mu); }
static inline void mock_lock(mock_mutex_t *mu)         { EnterCriticalSection(mu); }
static inline void mock_unlock(mock_mutex_t *mu)       { LeaveCriticalSection(mu); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
typedef pthread_mutex_t mock_mutex_t;
typedef int test_sock_t;
#define TEST_INVALID_SOCK (-1)
static inline void mock_lock_init(mock_mutex_t *mu)    { pthread_mutex_init(mu, NULL); }
static inline void mock_lock_destroy(mock_mutex_t *mu) { pthread_mutex_destroy(mu); }
static inline void mock_lock(mock_mutex_t *mu)         { pthread_mutex_lock(mu); }
static inline void mock_unlock(mock_mutex_t *mu)       { pthread_mutex_unlock(mu); }
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_ble_hci.h"
#include "iccoa_rtl8761b_fw.h"

static int g_pass = 0;
static int g_fail = 0;

#define TEST_CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s (line %d): %s\n", __func__, __LINE__, (msg)); \
        g_fail++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int before = g_fail; \
    printf("[RUN ] %s ...\n", #fn); \
    fn(); \
    if (g_fail == before) { \
        g_pass++; \
        printf("[PASS] %s\n", #fn); \
    } \
} while (0)

/* ============================================================================
 * In-Memory Mock RTL8761B Controller & BLE Peer Simulator
 * ============================================================================ */

#define MOCK_Q_CAP 64u

typedef struct mock_pkt {
    size_t  len;
    uint8_t data[1032];
} mock_pkt_t;

typedef struct mock_rtl_ctrl {
    mock_mutex_t mu;
    bool     mu_inited;
    bool     ready;
    uint16_t lmp_subver;
    uint8_t  rom_ver;
    uint16_t le_acl_mtu;
    uint8_t  le_acl_max_pkts;
    uint16_t br_acl_mtu;
    uint16_t br_acl_max_pkts;
    uint8_t  bd_addr_lsb[6];
    int8_t   adv_tx_pwr;

    /* Recorded HCI state */
    uint32_t reset_count;
    uint32_t read_ver_count;
    uint32_t read_rom_ver_count;
    uint32_t read_buf_size_count;
    uint32_t dle_cmd_count;
    uint32_t dl_frag_count;
    uint32_t adv_enable_calls;
    uint32_t adv_disable_calls;
    uint32_t disconnect_calls;
    bool     adv_enabled;
    uint8_t  last_adv_len;
    uint8_t  last_adv_data[31];
    uint8_t  last_sr_len;
    uint8_t  last_sr_data[31];
    bool     le_evt_mask_seen;
    uint8_t  last_le_evt_mask[8];

    /* Reassembled 0xFC20 download image */
    uint8_t  dl_buf[32768];
    size_t   dl_len;
    uint8_t  dl_indices[256];
    uint32_t dl_idx_count;

    /* Fault injection & timing knobs for P0 regression / v2.0.4 flow-control tests */
    uint32_t fail_adv_data_once;
    uint32_t fail_adv_enable_once;
    uint32_t adv_cmd_delay_ms;
    bool     fail_dle_cmd;
    bool     manual_ncp;
    uint32_t ctrl_inflight;
    uint32_t max_observed_inflight;
    uint32_t hook_calls;
    void    (*on_acl_tx_hook)(struct mock_rtl_ctrl *m, uint16_t conn_hdl);
    void    *hook_user;
    void    (*on_acl_tx_unlocked_hook)(struct mock_rtl_ctrl *m, uint16_t conn_hdl, void *user);
    uint32_t acl_tx_attempts;
    uint32_t fail_acl_on_call;

    /* Direct USB lifecycle hook counters (v2.0.1 BT Hub coexistence tests) */
    uint32_t acquire_calls;
    uint32_t release_calls;
    bool     attached;

    /* Event queue (controller -> host) */
    mock_pkt_t evt_q[MOCK_Q_CAP];
    uint32_t   evt_h, evt_t, evt_n;

    /* ACL RX queue (peer -> host) */
    mock_pkt_t acl_rx_q[MOCK_Q_CAP];
    uint32_t   arx_h, arx_t, arx_n;

    /* ACL TX capture (host -> peer) + reassembled L2CAP PDUs */
    mock_pkt_t acl_tx_pkts[MOCK_Q_CAP];
    uint32_t   acl_tx_count;

    uint8_t    peer_l2_buf[1024];
    uint16_t   peer_l2_expected;
    uint16_t   peer_l2_got;
    uint16_t   peer_l2_cid;
    bool       peer_l2_active;

    mock_pkt_t att_tx_pdus[MOCK_Q_CAP];
    uint32_t   att_tx_count;
} mock_rtl_ctrl_t;

static void mock_init(mock_rtl_ctrl_t *m, uint16_t initial_lmp_subver, uint8_t rom_ver) {
    memset(m, 0, sizeof(*m));
    mock_lock_init(&m->mu);
    m->mu_inited  = true;
    m->ready      = true;
    m->lmp_subver      = initial_lmp_subver;
    m->rom_ver         = rom_ver;
    m->le_acl_mtu      = 27u; /* Classic BLE 4.x/5.0 small ACL packet size to test fragmentation! */
    m->le_acl_max_pkts = 8u;
    m->br_acl_mtu      = 1021u;
    m->br_acl_max_pkts = 6u;
    m->adv_tx_pwr      = 4;
    /* BD_ADDR LSB-first: canonical 11:22:33:44:55:66 */
    m->bd_addr_lsb[0] = 0x66;
    m->bd_addr_lsb[1] = 0x55;
    m->bd_addr_lsb[2] = 0x44;
    m->bd_addr_lsb[3] = 0x33;
    m->bd_addr_lsb[4] = 0x22;
    m->bd_addr_lsb[5] = 0x11;
}

static void mock_destroy(mock_rtl_ctrl_t *m) {
    if (m && m->mu_inited) {
        mock_lock_destroy(&m->mu);
        m->mu_inited = false;
    }
}

static void mock_push_evt(mock_rtl_ctrl_t *m, const uint8_t *evt, size_t len) {
    assert(m->evt_n < MOCK_Q_CAP);
    mock_pkt_t *p = &m->evt_q[m->evt_t];
    p->len = len;
    memcpy(p->data, evt, len);
    m->evt_t = (m->evt_t + 1u) % MOCK_Q_CAP;
    m->evt_n++;
}

static void mock_push_cmd_complete(mock_rtl_ctrl_t *m, uint16_t opcode,
                                   const uint8_t *ret, size_t ret_len) {
    uint8_t evt[260];
    evt[0] = ICCOA_HCI_EVT_CMD_COMPLETE;
    evt[1] = (uint8_t)(3u + ret_len);
    evt[2] = 1u; /* num_hci_cmd_pkts */
    iccoa_wr_le16(evt + 3u, opcode);
    if (ret_len > 0u && ret) {
        memcpy(evt + 5u, ret, ret_len);
    }
    mock_push_evt(m, evt, 5u + ret_len);
}

static void mock_push_cmd_status(mock_rtl_ctrl_t *m, uint16_t opcode, uint8_t status) {
    uint8_t evt[6];
    evt[0] = ICCOA_HCI_EVT_CMD_STATUS;
    evt[1] = 4u;
    evt[2] = status;
    evt[3] = 1u;
    iccoa_wr_le16(evt + 4u, opcode);
    mock_push_evt(m, evt, 6u);
}

static void mock_inject_le_connect(mock_rtl_ctrl_t *m, uint16_t conn_handle) {
    uint8_t evt[21];
    memset(evt, 0, sizeof(evt));
    evt[0] = ICCOA_HCI_EVT_LE_META;
    evt[1] = 19u;
    evt[2] = ICCOA_HCI_LE_SUBEVT_CONN_COMP;
    evt[3] = 0x00u; /* status */
    iccoa_wr_le16(evt + 4u, conn_handle);
    evt[6] = 0x01u; /* role = peripheral */
    evt[7] = 0x01u; /* peer random addr */
    evt[8] = 0xAA; evt[9] = 0xBB; evt[10] = 0xCC; evt[11] = 0xDD; evt[12] = 0xEE; evt[13] = 0x55;
    m->adv_enabled = false;
    mock_push_evt(m, evt, sizeof(evt));
}

static void mock_inject_disconnect(mock_rtl_ctrl_t *m, uint16_t conn_handle, uint8_t reason) {
    uint8_t evt[6];
    evt[0] = ICCOA_HCI_EVT_DISCONN_COMPLETE;
    evt[1] = 4u;
    evt[2] = 0x00u;
    iccoa_wr_le16(evt + 3u, conn_handle);
    evt[5] = reason;
    mock_push_evt(m, evt, sizeof(evt));
}

/* Inject HCI Number_Of_Completed_Packets (0x13) using BT Core Spec §7.7.19 non-interleaved layout. */
static void mock_inject_ncp_multi(mock_rtl_ctrl_t *m, uint8_t n,
                                  const uint16_t *hdls, const uint16_t *cnts) {
    uint8_t evt[260];
    evt[0] = ICCOA_HCI_EVT_NUM_COMP_PKTS;
    evt[1] = (uint8_t)(1u + 4u * (size_t)n);
    evt[2] = n;
    for (uint8_t i = 0u; i < n; i++) {
        iccoa_wr_le16(evt + 3u + 2u * (size_t)i, hdls[i]);
        iccoa_wr_le16(evt + 3u + 2u * (size_t)n + 2u * (size_t)i, cnts[i]);
    }
    mock_push_evt(m, evt, 3u + 4u * (size_t)n);
}

static void mock_inject_data_buf_overflow(mock_rtl_ctrl_t *m, uint8_t link_type) {
    uint8_t evt[3];
    evt[0] = ICCOA_HCI_EVT_DATA_BUF_OVERFLOW;
    evt[1] = 1u;
    evt[2] = link_type;
    mock_push_evt(m, evt, sizeof(evt));
}

static void mock_inject_hw_error(mock_rtl_ctrl_t *m, uint8_t code) {
    uint8_t evt[3];
    evt[0] = ICCOA_HCI_EVT_HARDWARE_ERROR;
    evt[1] = 1u;
    evt[2] = code;
    mock_push_evt(m, evt, sizeof(evt));
}

static void mock_inject_le_dle_change(mock_rtl_ctrl_t *m, uint16_t conn_handle,
                                      uint16_t tx_octets, uint16_t tx_time,
                                      uint16_t rx_octets, uint16_t rx_time) {
    uint8_t evt[13];
    evt[0] = ICCOA_HCI_EVT_LE_META;
    evt[1] = 11u;
    evt[2] = ICCOA_HCI_LE_SUBEVT_DATA_LEN_CHG;
    iccoa_wr_le16(evt + 3u, conn_handle);
    iccoa_wr_le16(evt + 5u, tx_octets);
    iccoa_wr_le16(evt + 7u, tx_time);
    iccoa_wr_le16(evt + 9u, rx_octets);
    iccoa_wr_le16(evt + 11u, rx_time);
    mock_push_evt(m, evt, sizeof(evt));
}

static void mock_inject_le_conn_update(mock_rtl_ctrl_t *m, uint8_t status,
                                       uint16_t conn_handle, uint16_t interval,
                                       uint16_t latency, uint16_t timeout) {
    uint8_t evt[12];
    evt[0] = ICCOA_HCI_EVT_LE_META;
    evt[1] = 10u;
    evt[2] = ICCOA_HCI_LE_SUBEVT_CONN_UPDATE;
    evt[3] = status;
    iccoa_wr_le16(evt + 4u, conn_handle);
    iccoa_wr_le16(evt + 6u, interval);
    iccoa_wr_le16(evt + 8u, latency);
    iccoa_wr_le16(evt + 10u, timeout);
    mock_push_evt(m, evt, sizeof(evt));
}

/* Inject peer->host ATT PDU split into fragments of `frag_mtu` bytes (tests ACL PB reassembly!) */
static void mock_inject_peer_att(mock_rtl_ctrl_t *m, uint16_t conn_handle,
                                 const uint8_t *att_pdu, size_t att_len, size_t frag_mtu) {
    uint8_t l2[4u + 1024u];
    iccoa_wr_le16(l2 + 0u, (uint16_t)att_len);
    iccoa_wr_le16(l2 + 2u, ICCOA_L2CAP_CID_ATT);
    memcpy(l2 + 4u, att_pdu, att_len);
    size_t total = 4u + att_len;
    if (frag_mtu < 8u) frag_mtu = 27u;

    size_t off = 0u;
    while (off < total) {
        size_t chunk = ICCOA_MIN(total - off, frag_mtu);
        assert(m->arx_n < MOCK_Q_CAP);
        mock_pkt_t *p = &m->acl_rx_q[m->arx_t];
        uint16_t pb = (off == 0u) ? 0x2000u : 0x1000u; /* Controller->Host: PB=0b10 first, 0b01 cont */
        iccoa_wr_le16(p->data + 0u, (uint16_t)((conn_handle & 0x0FFFu) | pb));
        iccoa_wr_le16(p->data + 2u, (uint16_t)chunk);
        memcpy(p->data + 4u, l2 + off, chunk);
        p->len = 4u + chunk;
        m->arx_t = (m->arx_t + 1u) % MOCK_Q_CAP;
        m->arx_n++;
        off += chunk;
    }
}

static int mock_send_cmd(void *impl, const uint8_t *cmd, size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    if (!m->ready || len < 3u) { mock_unlock(&m->mu); return ICCOA_ERR_IO; }
    uint16_t op = iccoa_rd_le16(cmd);
    uint8_t plen = cmd[2];
    const uint8_t *p = cmd + 3u;
    if ((size_t)plen + 3u != len) { mock_unlock(&m->mu); return ICCOA_ERR_PROTO; }

    int res = ICCOA_OK;
    switch (op) {
        case ICCOA_HCI_OP_RESET: {
            m->reset_count++;
            m->adv_enabled = false;
            /* Real RTL8761B preserves RAM patch across HCI_Reset! */
            uint8_t st = 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
        case ICCOA_HCI_OP_READ_LOCAL_VER: {
            m->read_ver_count++;
            uint8_t ret[9];
            ret[0] = 0x00u; /* status */
            ret[1] = 0x0Au; /* HCI 5.1 */
            iccoa_wr_le16(ret + 2u, 0x000Bu); /* RTL8761BU */
            ret[4] = 0x0Au; /* LMP 5.1 */
            iccoa_wr_le16(ret + 5u, ICCOA_RTL_MANUFACTURER_ID);
            iccoa_wr_le16(ret + 7u, m->lmp_subver);
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_RTL_HCI_OP_READ_ROM_VER: {
            m->read_rom_ver_count++;
            uint8_t ret[2] = { 0x00u, m->rom_ver };
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_RTL_HCI_OP_DOWNLOAD: {
            if (plen < 1u) { res = ICCOA_ERR_PROTO; break; }
            uint8_t idx = p[0];
            size_t dlen = (size_t)plen - 1u;
            if (idx == 0x00u) {
                m->dl_len = 0u;
                m->dl_idx_count = 0u;
            }
            if (m->dl_idx_count < sizeof(m->dl_indices)) {
                m->dl_indices[m->dl_idx_count++] = idx;
            }
            if (m->dl_len + dlen <= sizeof(m->dl_buf)) {
                memcpy(m->dl_buf + m->dl_len, p + 1u, dlen);
                m->dl_len += dlen;
            }
            m->dl_frag_count++;
            if ((idx & 0x80u) != 0u && m->dl_len >= 4u) {
                /* Final fragment activates patched RAM firmware (lmp_subver = fw_version & 0xFFFF) */
                uint32_t trailer_ver = iccoa_rd_le32(m->dl_buf + m->dl_len - 4u);
                m->lmp_subver = (uint16_t)(trailer_ver & 0xFFFFu);
            }
            uint8_t ret[2] = { 0x00u, idx };
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_HCI_OP_READ_BD_ADDR: {
            uint8_t ret[7];
            ret[0] = 0x00u;
            memcpy(ret + 1u, m->bd_addr_lsb, 6u);
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_HCI_OP_LE_SET_EVENT_MASK: {
            if (plen == 8u) {
                memcpy(m->last_le_evt_mask, p, 8u);
                m->le_evt_mask_seen = true;
            }
            uint8_t st = 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
        case ICCOA_HCI_OP_LE_READ_BUF_SIZE: {
            uint8_t ret[4];
            ret[0] = 0x00u;
            iccoa_wr_le16(ret + 1u, m->le_acl_mtu);
            ret[3] = m->le_acl_max_pkts;
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_HCI_OP_READ_BUFFER_SIZE: {
            m->read_buf_size_count++;
            uint8_t ret[8];
            ret[0] = 0x00u;
            iccoa_wr_le16(ret + 1u, m->br_acl_mtu);
            ret[3] = 60u; /* SCO MTU */
            iccoa_wr_le16(ret + 4u, m->br_acl_max_pkts);
            iccoa_wr_le16(ret + 6u, 8u); /* SCO pkts */
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_HCI_OP_LE_WRITE_SUG_DEF_DL: {
            m->dle_cmd_count++;
            uint8_t st = m->fail_dle_cmd ? 0x01u : 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
        case ICCOA_HCI_OP_LE_READ_ADV_TXPWR: {
            uint8_t ret[2] = { 0x00u, (uint8_t)m->adv_tx_pwr };
            mock_push_cmd_complete(m, op, ret, sizeof(ret));
            break;
        }
        case ICCOA_HCI_OP_LE_SET_ADV_DATA: {
            if (m->fail_adv_data_once > 0u) {
                m->fail_adv_data_once--;
                uint8_t st = 0x0Cu;
                mock_push_cmd_complete(m, op, &st, 1u);
                break;
            }
            if (plen == 32u) {
                m->last_adv_len = p[0];
                memcpy(m->last_adv_data, p + 1u, 31u);
            }
            uint8_t st = 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
        case ICCOA_HCI_OP_LE_SET_SCAN_RSP: {
            if (plen == 32u) {
                m->last_sr_len = p[0];
                memcpy(m->last_sr_data, p + 1u, 31u);
            }
            uint8_t st = 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
        case ICCOA_HCI_OP_LE_SET_ADV_ENABLE: {
            bool en = (plen >= 1u && p[0] != 0u);
            uint32_t delay_ms = m->adv_cmd_delay_ms;
            if (delay_ms > 0u) {
                mock_unlock(&m->mu);
                iccoa_sleep_ms(delay_ms);
                mock_lock(&m->mu);
            }
            if (en) {
                if (m->fail_adv_enable_once > 0u) {
                    m->fail_adv_enable_once--;
                    uint8_t st = 0x0Cu;
                    mock_push_cmd_complete(m, op, &st, 1u);
                    break;
                }
                m->adv_enable_calls++;
                m->adv_enabled = true;
                uint8_t st = 0x00u;
                mock_push_cmd_complete(m, op, &st, 1u);
            } else {
                m->adv_disable_calls++;
                uint8_t st = m->adv_enabled ? 0x00u : 0x0Cu; /* Test benign 0x0C handling! */
                m->adv_enabled = false;
                mock_push_cmd_complete(m, op, &st, 1u);
            }
            break;
        }
        case ICCOA_HCI_OP_DISCONNECT: {
            m->disconnect_calls++;
            mock_push_cmd_status(m, op, 0x00u);
            break;
        }
        default: {
            uint8_t st = 0x00u;
            mock_push_cmd_complete(m, op, &st, 1u);
            break;
        }
    }
    mock_unlock(&m->mu);
    return res;
}

static int mock_recv_evt(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    if (!m->ready) { mock_unlock(&m->mu); return ICCOA_ERR_USB_UNPLUGGED; }
    if (m->evt_n == 0u) { mock_unlock(&m->mu); return 0; }
    mock_pkt_t *p = &m->evt_q[m->evt_h];
    size_t n = ICCOA_MIN(p->len, cap);
    memcpy(buf, p->data, n);
    m->evt_h = (m->evt_h + 1u) % MOCK_Q_CAP;
    m->evt_n--;
    mock_unlock(&m->mu);
    return (int)n;
}

static int mock_send_acl(void *impl, const uint8_t *acl, size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    if (!m->ready || len < 4u) { mock_unlock(&m->mu); return ICCOA_ERR_IO; }
    m->acl_tx_attempts++;
    if (m->fail_acl_on_call > 0u && m->acl_tx_attempts == m->fail_acl_on_call) {
        mock_unlock(&m->mu);
        return ICCOA_ERR_IO;
    }
    if (m->acl_tx_count < MOCK_Q_CAP) {
        m->acl_tx_pkts[m->acl_tx_count].len = len;
        memcpy(m->acl_tx_pkts[m->acl_tx_count].data, acl, len);
        m->acl_tx_count++;
    }

    /* Peer-side HCI ACL -> L2CAP reassembly */
    uint16_t hflags = iccoa_rd_le16(acl);
    uint16_t hdl    = (uint16_t)(hflags & 0x0FFFu);
    uint8_t  pb     = (uint8_t)((hflags >> 12) & 0x03u);
    uint16_t dlen   = iccoa_rd_le16(acl + 2u);
    const uint8_t *pl = acl + 4u;
    if (pb == 0x00u || pb == 0x02u) {
        assert(dlen >= 4u);
        m->peer_l2_expected = iccoa_rd_le16(pl);
        m->peer_l2_cid      = iccoa_rd_le16(pl + 2u);
        size_t body         = (size_t)dlen - 4u;
        memcpy(m->peer_l2_buf, pl + 4u, body);
        m->peer_l2_got    = (uint16_t)body;
        m->peer_l2_active = true;
    } else if (pb == 0x01u && m->peer_l2_active) {
        memcpy(m->peer_l2_buf + m->peer_l2_got, pl, dlen);
        m->peer_l2_got = (uint16_t)(m->peer_l2_got + dlen);
    }
    if (m->peer_l2_active && m->peer_l2_got >= m->peer_l2_expected) {
        if (m->peer_l2_cid == ICCOA_L2CAP_CID_ATT && m->att_tx_count < MOCK_Q_CAP) {
            m->att_tx_pdus[m->att_tx_count].len = m->peer_l2_expected;
            memcpy(m->att_tx_pdus[m->att_tx_count].data, m->peer_l2_buf, m->peer_l2_expected);
            m->att_tx_count++;
        }
        m->peer_l2_active = false;
    }

    m->ctrl_inflight++;
    if (m->ctrl_inflight > m->max_observed_inflight) {
        m->max_observed_inflight = m->ctrl_inflight;
    }
    if (!m->manual_ncp) {
        uint16_t one_cnt = 1u;
        mock_inject_ncp_multi(m, 1u, &hdl, &one_cnt);
        if (m->ctrl_inflight > 0u) m->ctrl_inflight--;
    }
    if (m->on_acl_tx_hook) {
        m->on_acl_tx_hook(m, hdl);
    }
    void (*unlocked_hook)(struct mock_rtl_ctrl *, uint16_t, void *) = m->on_acl_tx_unlocked_hook;
    void *hook_user = m->hook_user;
    mock_unlock(&m->mu);
    if (unlocked_hook) {
        unlocked_hook(m, hdl, hook_user);
    }
    return ICCOA_OK;
}

static int mock_recv_acl(void *impl, uint8_t *buf, size_t cap, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    if (!m->ready) { mock_unlock(&m->mu); return ICCOA_ERR_USB_UNPLUGGED; }
    if (m->arx_n == 0u) { mock_unlock(&m->mu); return 0; }
    mock_pkt_t *p = &m->acl_rx_q[m->arx_h];
    size_t n = ICCOA_MIN(p->len, cap);
    memcpy(buf, p->data, n);
    m->arx_h = (m->arx_h + 1u) % MOCK_Q_CAP;
    m->arx_n--;
    mock_unlock(&m->mu);
    return (int)n;
}

static bool mock_is_ready(void *impl) {
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    bool r = m->ready;
    mock_unlock(&m->mu);
    return r;
}

static int mock_poll_rx(void *impl, uint32_t timeout_ms) {
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    if (!m->ready) { mock_unlock(&m->mu); return ICCOA_ERR_USB_UNPLUGGED; }
    int mask = 0;
    if (m->evt_n > 0u) mask |= ICCOA_HCI_POLL_EVT;
    if (m->arx_n > 0u) mask |= ICCOA_HCI_POLL_ACL;
    mock_unlock(&m->mu);
    if (mask == 0 && timeout_ms > 0u) {
        iccoa_sleep_ms(1u);
    }
    return mask;
}

static const iccoa_hci_transport_ops_t g_mock_ops_nopoll = {
    .send_cmd = mock_send_cmd,
    .recv_evt = mock_recv_evt,
    .send_acl = mock_send_acl,
    .recv_acl = mock_recv_acl,
    .is_ready = mock_is_ready,
    .poll_rx  = NULL
};

static const iccoa_hci_transport_ops_t g_mock_ops = {
    .send_cmd = mock_send_cmd,
    .recv_evt = mock_recv_evt,
    .send_acl = mock_send_acl,
    .recv_acl = mock_recv_acl,
    .is_ready = mock_is_ready,
    .poll_rx  = mock_poll_rx
};

static int mock_acquire(void *impl) {
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    m->acquire_calls++;
    m->attached = true;
    m->ready    = true;
    mock_unlock(&m->mu);
    return ICCOA_OK;
}

static void mock_release(void *impl) {
    mock_rtl_ctrl_t *m = (mock_rtl_ctrl_t *)impl;
    mock_lock(&m->mu);
    m->release_calls++;
    m->attached = false;
    m->ready    = false;
    m->evt_h = m->evt_t = m->evt_n = 0u;
    m->arx_h = m->arx_t = m->arx_n = 0u;
    mock_unlock(&m->mu);
}

static const iccoa_hci_transport_ops_t g_mock_ops_lifecycle = {
    .send_cmd = mock_send_cmd,
    .recv_evt = mock_recv_evt,
    .send_acl = mock_send_acl,
    .recv_acl = mock_recv_acl,
    .is_ready = mock_is_ready,
    .poll_rx  = mock_poll_rx,
    .acquire  = mock_acquire,
    .release  = mock_release
};

static iccoa_hci_transport_t mock_as_transport(mock_rtl_ctrl_t *m) {
    iccoa_hci_transport_t t = { &g_mock_ops, m };
    return t;
}

static iccoa_hci_transport_t mock_as_lifecycle_transport(mock_rtl_ctrl_t *m) {
    iccoa_hci_transport_t t = { &g_mock_ops_lifecycle, m };
    return t;
}

static void drain_engine(iccoa_ble_hci_t *ctx) {
    for (int i = 0; i < 64; i++) {
        if (iccoa_ble_hci_poll_once(ctx, 0u) <= 0) break;
    }
}

/* ============================================================================
 * Callback Recorder
 * ============================================================================ */

typedef struct cb_rec {
    int                     client_calls;
    int                     notify_calls;
    int                     conn_calls;
    int                     disc_calls;
    iccoa_ble_client_info_t last_client;
    char                    last_server_json[ICCOA_BLE_MAX_JSON_LEN];
    uint16_t                last_conn_handle;
    uint8_t                 last_disc_reason;
} cb_rec_t;

static void rec_on_client(void *user, const iccoa_ble_client_info_t *client,
                          const char *raw_json, size_t raw_len) {
    (void)raw_json; (void)raw_len;
    cb_rec_t *r = (cb_rec_t *)user;
    r->client_calls++;
    r->last_client = *client;
}

static void rec_on_notify(void *user, const iccoa_ble_client_info_t *client,
                          const char *server_json, size_t json_len) {
    (void)client;
    cb_rec_t *r = (cb_rec_t *)user;
    r->notify_calls++;
    size_t n = ICCOA_MIN(json_len, sizeof(r->last_server_json) - 1u);
    memcpy(r->last_server_json, server_json, n);
    r->last_server_json[n] = '\0';
}

static void rec_on_conn(void *user, uint16_t h, uint8_t t, const uint8_t a[6]) {
    (void)t; (void)a;
    cb_rec_t *r = (cb_rec_t *)user;
    r->conn_calls++;
    r->last_conn_handle = h;
}

static void rec_on_disc(void *user, uint16_t h, uint8_t reason) {
    (void)h;
    cb_rec_t *r = (cb_rec_t *)user;
    r->disc_calls++;
    r->last_disc_reason = reason;
}

/* ============================================================================
 * Test Cases
 * ============================================================================ */

static void test_usb_dongle_whitelist_and_epatch_parser(void) {
    /* Whitelisted Realtek RTL8761B family */
    TEST_CHECK(iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0x8771u), "0BDA:8771 must match");
    TEST_CHECK(iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0xA725u), "0BDA:A725 must match");
    TEST_CHECK(iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0x877Bu), "0BDA:877B must match");
    TEST_CHECK(iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0xB85Bu), "0BDA:B85B must match");

    /* Strict zero-intrusion rejection of Apple, Huawei/Honor, Samsung, Google AOA, non-BT Realtek */
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x05ACu, 0x12A8u), "Apple must be rejected");
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x12D1u, 0x107Eu), "Huawei must be rejected");
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x339Bu, 0x107Eu), "Honor must be rejected");
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x04E8u, 0x6860u), "Samsung phone must be rejected");
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x18D1u, 0x2D01u), "Google AOA must be rejected");
    TEST_CHECK(!iccoa_ble_usb_is_supported_dongle(0x0BDAu, 0x8153u), "Realtek Ethernet must be rejected");
    TEST_CHECK(iccoa_ble_usb_is_bt_hci_interface(0xE0u, 0x01u, 0x01u), "BT HCI class must match");
    TEST_CHECK(!iccoa_ble_usb_is_bt_hci_interface(0xFFu, 0xFFu, 0x00u), "AOA class must not match");

    /* Embedded 34,428 B EPATCH parsing for both rom_ver=0 and rom_ver=1 */
    TEST_CHECK(sizeof(iccoa_rtl8761b_fw_data) == 34428u, "Embedded FW must be 34,428 bytes");
    iccoa_rtl_epatch_info_t info0, info1;
    TEST_CHECK(iccoa_rtl_epatch_select_patch(iccoa_rtl8761b_fw_data, sizeof(iccoa_rtl8761b_fw_data), 0u, &info0) == ICCOA_OK,
               "rom_ver=0 select must succeed");
    TEST_CHECK(info0.fw_version == 0xD89964CDu, "fw_version must be 0xD89964CD");
    TEST_CHECK(info0.selected_chip_id == 1u && info0.patch_len == 14012u && info0.patch_offset == 48u,
               "patch[0] mismatch");
    TEST_CHECK(info0.has_project_id && info0.project_id == 0x0Eu, "project_id must be 0x0E");

    TEST_CHECK(iccoa_rtl_epatch_select_patch(iccoa_rtl8761b_fw_data, sizeof(iccoa_rtl8761b_fw_data), 1u, &info1) == ICCOA_OK,
               "rom_ver=1 select must succeed");
    TEST_CHECK(info1.selected_chip_id == 2u && info1.patch_len == 20212u && info1.patch_offset == 14144u,
               "patch[1] mismatch");
    TEST_CHECK(iccoa_rtl_epatch_select_patch(iccoa_rtl8761b_fw_data, sizeof(iccoa_rtl8761b_fw_data), 9u, &info1) == ICCOA_ERR_NOT_FOUND,
               "unknown rom_ver must return NOT_FOUND");

    /* Verify tail signature guard */
    uint8_t bad_fw[32];
    memcpy(bad_fw, iccoa_rtl8761b_fw_data, sizeof(bad_fw));
    TEST_CHECK(iccoa_rtl_epatch_select_patch(bad_fw, sizeof(bad_fw), 1u, &info1) == ICCOA_ERR_CRC,
               "bad tail signature must fail");
}

static void test_cold_boot_epatch_download_0x8761(void) {
    mock_rtl_ctrl_t m;
    mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_ROM /* 0x8761 */, 1u /* rom_ver=1 -> chip_id=2 */);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    cfg.fw_override_path[0] = '\0'; /* Force embedded 34,428 B firmware */
    cfg.cfg_override_path[0] = '\0';
    /* Override broadcast car_id with OEM MIB3 classic BT MAC */
    const uint8_t oem_mac[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    cfg.has_car_id_override = true;
    memcpy(cfg.car_id, oem_mac, 6u);

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(ctx != NULL, "create failed");
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "cold boot init failed");

    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.initialized, "must be initialized");
    TEST_CHECK(st.fw_patched_this_boot, "must have patched FW on cold boot 0x8761");
    TEST_CHECK(!st.fw_used_external_file, "must use embedded FW");
    TEST_CHECK(st.lmp_subver_initial == 0x8761u, "initial subver must be 0x8761");
    TEST_CHECK(st.lmp_subver_active == 0x64CDu, "active subver must upgrade to 0x64CD");
    TEST_CHECK(st.rom_version == 1u, "rom_version must be 1");
    TEST_CHECK(m.read_rom_ver_count == 1u, "0xFC6D called once");
    /* 20212 / 252 = 80 full + 1 tail (52B) = 81 fragments */
    TEST_CHECK(m.dl_frag_count == 81u && st.fw_frags_sent == 81u, "expected 81 fragments of 0xFC20");
    TEST_CHECK(m.dl_len == 20212u, "downloaded payload must be 20,212 B");
    TEST_CHECK(m.dl_indices[0] == 0x00u && m.dl_indices[79] == 0x4Fu && m.dl_indices[80] == (0x50u | 0x80u),
               "fragment index sequence 0..79, 0xD0 mismatch");

    /* Byte-exact check of downloaded patch body + patched fw_version trailer */
    TEST_CHECK(memcmp(m.dl_buf, iccoa_rtl8761b_fw_data + 14144u, 20212u - 4u) == 0,
               "downloaded patch body byte mismatch");
    TEST_CHECK(iccoa_rd_le32(m.dl_buf + 20212u - 4u) == 0xD89964CDu,
               "last 4 bytes must be replaced with fw_version 0xD89964CD");

    /* Check BD_ADDR read & OEM car_id override */
    char bd_str[18];
    TEST_CHECK(iccoa_ble_hci_get_bd_addr(ctx, NULL, bd_str), "get_bd_addr failed");
    TEST_CHECK(strcmp(bd_str, "11:22:33:44:55:66") == 0, "BD_ADDR formatting mismatch");
    TEST_CHECK(memcmp(st.active_car_id, oem_mac, 6u) == 0, "car_id override mismatch");
    TEST_CHECK(m.adv_enabled && st.adv_enabled, "advertising must be enabled after init");

    iccoa_ble_hci_destroy(ctx);
}

static void test_warm_restart_skip_0x64cd(void) {
    mock_rtl_ctrl_t m;
    mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_PATCH /* 0x64CD */, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    /* No car_id override -> must fall back to canonical MSB-first dongle BD_ADDR */
    cfg.has_car_id_override = false;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(ctx != NULL, "create failed");
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "warm restart init failed");

    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(!st.fw_patched_this_boot, "warm restart must skip EPATCH download");
    TEST_CHECK(m.read_rom_ver_count == 0u, "must not call 0xFC6D on 0x64CD");
    TEST_CHECK(m.dl_frag_count == 0u, "must send 0 0xFC20 fragments on 0x64CD");
    TEST_CHECK(st.lmp_subver_active == 0x64CDu, "subver stays 0x64CD");

    const uint8_t exp_id[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    TEST_CHECK(memcmp(st.active_car_id, exp_id, 6u) == 0, "fallback car_id must reverse LSB BD_ADDR");
    TEST_CHECK(m.adv_enabled, "advertising must be enabled");

    iccoa_ble_hci_destroy(ctx);
}

static void test_adv_scanrsp_bytes_and_hot_update(void) {
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    const uint8_t car_id[6] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x12, 0x34 };
    cfg.has_car_id_override = true;
    memcpy(cfg.car_id, car_id, 6u);
    cfg.rssi_threshold = -60;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "init failed");

    /* Exact byte verification of 27-byte ICCOA 0xFCFB ADV Data */
    TEST_CHECK(m.last_adv_len == 27u, "ADV len must be 27 B");
    /* Flags: 02 01 06 */
    TEST_CHECK(m.last_adv_data[0] == 0x02 && m.last_adv_data[1] == 0x01 && m.last_adv_data[2] == 0x06, "Flags mismatch");
    /* UUID16 0xFCFB: 03 03 FB FC */
    TEST_CHECK(m.last_adv_data[3] == 0x03 && m.last_adv_data[4] == 0x03 &&
               m.last_adv_data[5] == 0xFB && m.last_adv_data[6] == 0xFC, "UUID 0xFCFB mismatch");
    /* Service Data 0x0001: 13 16 01 00 [16B payload] */
    TEST_CHECK(m.last_adv_data[7] == 0x13 && m.last_adv_data[8] == 0x16 &&
               m.last_adv_data[9] == 0x01 && m.last_adv_data[10] == 0x00, "SvcData 0x0001 hdr mismatch");
    TEST_CHECK(m.last_adv_data[11] == 0x01 && m.last_adv_data[12] == 0x05, "version 1.5 mismatch");
    TEST_CHECK(m.last_adv_data[13] == 0x01, "initial serial must be 1");
    TEST_CHECK(memcmp(m.last_adv_data + 14u, car_id, 6u) == 0, "car_id bytes mismatch");
    /* model_id 00000000 + vendor_data 0000 */
    TEST_CHECK(m.last_adv_data[20] == 0 && m.last_adv_data[21] == 0 &&
               m.last_adv_data[22] == 0 && m.last_adv_data[23] == 0 &&
               m.last_adv_data[24] == 0 && m.last_adv_data[25] == 0, "model_id/vendor_data must be zero");
    /* rssiThreshold = -60 (0xC4) */
    TEST_CHECK((int8_t)m.last_adv_data[26] == -60, "rssiThreshold must be -60 dBm");

    /* Exact byte verification of 23-byte ScanRsp (0x0002 + 16B name + TxPower 0x0A) */
    TEST_CHECK(m.last_sr_len == 23u, "ScanRsp len must be 23 B");
    TEST_CHECK(m.last_sr_data[0] == 0x13 && m.last_sr_data[1] == 0x16 &&
               m.last_sr_data[2] == 0x02 && m.last_sr_data[3] == 0x00, "ScanRsp 0x0002 hdr mismatch");
    TEST_CHECK(memcmp(m.last_sr_data + 4u, "VW Touareg\0\0\0\0\0\0", 16u) == 0, "ScanRsp 16B name mismatch");
    TEST_CHECK(m.last_sr_data[20] == 0x02 && m.last_sr_data[21] == 0x0A &&
               (int8_t)m.last_sr_data[22] == 4, "ScanRsp TxPower mismatch");

    /* Hot-update Wi-Fi credentials -> increments serial & refreshes ScanRsp name */
    iccoa_ble_wifi_creds_t w2;
    memset(&w2, 0, sizeof(w2));
    snprintf(w2.car_name, sizeof(w2.car_name), "Touareg P2878");
    snprintf(w2.ssid, sizeof(w2.ssid), "VW_5G_AP");
    snprintf(w2.psk, sizeof(w2.psk), "SuperSecret99");
    snprintf(w2.bssid, sizeof(w2.bssid), "00:90:4c:11:22:33");
    snprintf(w2.ip, sizeof(w2.ip), "10.174.189.1");
    w2.port    = 57209u;
    w2.channel = 36u; /* Should auto-convert to 5180 MHz */
    w2.wifi_type = 1002;
    TEST_CHECK(iccoa_ble_hci_update_wifi_creds(ctx, &w2) == ICCOA_OK, "hot update failed");
    TEST_CHECK(m.last_adv_data[13] == 0x02, "adv serial must increment to 2");
    TEST_CHECK(memcmp(m.last_sr_data + 4u, "Touareg P2878\0\0\0", 16u) == 0, "ScanRsp name hot-update failed");
    TEST_CHECK(m.adv_enabled, "advertising must remain enabled after hot update");

    char jbuf[512];
    int jlen = iccoa_ble_build_server_info_json(&w2, jbuf, sizeof(jbuf));
    TEST_CHECK(jlen > 0, "server JSON build failed");
    TEST_CHECK(strstr(jbuf, "\"freq\":5180") != NULL, "Ch36 must map to freq 5180");
    TEST_CHECK(strstr(jbuf, "\"port\":\"57209\"") != NULL, "port MUST be quoted string");
    TEST_CHECK(strstr(jbuf, "\"type\":1002") != NULL, "type must be 1002");

    iccoa_ble_hci_destroy(ctx);
}

static void test_att_discovery_samsung_and_xiaomi_flows(void) {
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);
    m.le_acl_mtu = 27u; /* Force ACL TX fragmentation & ACL RX reassembly! */

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.wifi.car_name, sizeof(cfg.wifi.car_name), "VW Touareg");
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "MIB3_Touareg_5G");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "Pass12345678");
    snprintf(cfg.wifi.bssid, sizeof(cfg.wifi.bssid), "aa:bb:cc:dd:ee:ff");
    snprintf(cfg.wifi.ip, sizeof(cfg.wifi.ip), "10.174.189.1");
    cfg.wifi.port      = 57209u;
    cfg.wifi.freq_mhz  = 5745u;
    cfg.wifi.wifi_type = 1002;

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs = {
        .on_client_info      = rec_on_client,
        .on_notify_sent      = rec_on_notify,
        .on_ble_connected    = rec_on_conn,
        .on_ble_disconnected = rec_on_disc,
        .user                = &rec
    };

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "init failed");

    /* --- Session 1: Samsung S26 Ultra (NO CCCD 0x2902 Write!) --- */
    const uint16_t h1 = 0x0040u;
    mock_inject_le_connect(&m, h1);
    drain_engine(ctx);
    TEST_CHECK(rec.conn_calls == 1 && rec.last_conn_handle == h1, "LE connect cb failed");

    /* 1. Exchange MTU Req (512) -> Exchange MTU Rsp (512) */
    uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
    mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == 1u && m.att_tx_pdus[0].len == 3u &&
               m.att_tx_pdus[0].data[0] == ICCOA_ATT_OP_EXCHANGE_MTU_RSP &&
               iccoa_rd_le16(m.att_tx_pdus[0].data + 1u) == 512u,
               "Exchange MTU Rsp mismatch");

    /* 2. Read By Group Type (0x10) Primary Services: GAP + GATT (16-bit), then UnionShare (128-bit) */
    uint8_t grp1[7] = { ICCOA_ATT_OP_READ_BY_GRP_REQ, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28 };
    mock_inject_peer_att(&m, h1, grp1, sizeof(grp1), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == 2u && m.att_tx_pdus[1].data[0] == ICCOA_ATT_OP_READ_BY_GRP_RSP &&
               m.att_tx_pdus[1].data[1] == 6u && m.att_tx_pdus[1].len == 14u,
               "GAP+GATT Read By Group Type mismatch");
    TEST_CHECK(iccoa_rd_le16(m.att_tx_pdus[1].data + 6u) == 0x1800u &&
               iccoa_rd_le16(m.att_tx_pdus[1].data + 12u) == 0x1801u,
               "GAP/GATT UUIDs mismatch");

    uint8_t grp2[7] = { ICCOA_ATT_OP_READ_BY_GRP_REQ, 0x0A, 0x00, 0xFF, 0xFF, 0x00, 0x28 };
    mock_inject_peer_att(&m, h1, grp2, sizeof(grp2), 27u);
    drain_engine(ctx);
    const uint8_t exp_union_svc[16] = {
        0x00, 0x91, 0x78, 0x56, 0x34, 0x12, 0x84, 0xBA,
        0x8A, 0x4F, 0x35, 0x99, 0x50, 0xC8, 0xBC, 0x2A
    };
    TEST_CHECK(m.att_tx_count == 3u && m.att_tx_pdus[2].data[0] == ICCOA_ATT_OP_READ_BY_GRP_RSP &&
               m.att_tx_pdus[2].data[1] == 20u &&
               iccoa_rd_le16(m.att_tx_pdus[2].data + 2u) == ICCOA_BLE_HDL_UNION_SVC &&
               iccoa_rd_le16(m.att_tx_pdus[2].data + 4u) == ICCOA_BLE_HDL_UNION_TX_CCCD &&
               memcmp(m.att_tx_pdus[2].data + 6u, exp_union_svc, 16u) == 0,
               "UnionShare 128-bit service discovery mismatch");

    /* 3. Read By Type (0x08) Characteristics (0x2803) inside UnionShare 0x000A..0x000F */
    uint8_t rbt[7] = { ICCOA_ATT_OP_READ_BY_TYPE_REQ, 0x0A, 0x00, 0x0F, 0x00, 0x03, 0x28 };
    mock_inject_peer_att(&m, h1, rbt, sizeof(rbt), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == 4u && m.att_tx_pdus[3].data[0] == ICCOA_ATT_OP_READ_BY_TYPE_RSP &&
               m.att_tx_pdus[3].data[1] == 21u && m.att_tx_pdus[3].len == 2u + 42u,
               "UnionShare 2 characteristics discovery mismatch");
    TEST_CHECK(iccoa_rd_le16(m.att_tx_pdus[3].data + 5u) == ICCOA_BLE_HDL_UNION_RX_VAL &&
               m.att_tx_pdus[3].data[7] == 0x01u, "...9101 handle/UUID mismatch");
    TEST_CHECK(iccoa_rd_le16(m.att_tx_pdus[3].data + 26u) == ICCOA_BLE_HDL_UNION_TX_VAL &&
               m.att_tx_pdus[3].data[28] == 0x02u, "...9102 handle/UUID mismatch");

    /* 4. Find Information (0x04) on 0x000F..0x000F -> discovers CCCD 0x2902 */
    uint8_t finfo[5] = { ICCOA_ATT_OP_FIND_INFO_REQ, 0x0F, 0x00, 0x0F, 0x00 };
    mock_inject_peer_att(&m, h1, finfo, sizeof(finfo), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == 5u && m.att_tx_pdus[4].data[0] == ICCOA_ATT_OP_FIND_INFO_RSP &&
               m.att_tx_pdus[4].data[1] == 0x01u &&
               iccoa_rd_le16(m.att_tx_pdus[4].data + 2u) == ICCOA_BLE_HDL_UNION_TX_CCCD &&
               iccoa_rd_le16(m.att_tx_pdus[4].data + 4u) == 0x2902u,
               "CCCD 0x2902 Find Information mismatch");

    /* 5. Read Req (0x0A) on GAP Device Name (0x0003) */
    uint8_t rd_name[3] = { ICCOA_ATT_OP_READ_REQ, 0x03, 0x00 };
    mock_inject_peer_att(&m, h1, rd_name, sizeof(rd_name), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == 6u && m.att_tx_pdus[5].data[0] == ICCOA_ATT_OP_READ_RSP &&
               m.att_tx_pdus[5].len == 1u + 10u &&
               memcmp(m.att_tx_pdus[5].data + 1u, "VW Touareg", 10u) == 0,
               "GAP Device Name read mismatch");

    /* 6. SAMSUNG S26U WRITE ...9101 WITHOUT EVER WRITING CCCD 0x2902!
     *    Includes escaped auth JSON inside pinCodeOrAuthentication + ACL 27B fragmentation! */
    const char *s26u_json =
        "{\"id\":\"a1b2c3d4e5f6\",\"model\":\"SM-S9480\",\"name\":\"Galaxy S26 Ultra\","
        "\"pinCodeOrAuthentication\":\"{\\\"pin\\\":\\\"123456\\\",\\\"ver\\\":1}\","
        "\"band\":1,\"mac\":\"02:00:00:00:00:00\",\"type\":1002}";
    uint8_t w_pdu[512];
    w_pdu[0] = ICCOA_ATT_OP_WRITE_REQ;
    iccoa_wr_le16(w_pdu + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    size_t sjlen = strlen(s26u_json);
    memcpy(w_pdu + 3u, s26u_json, sjlen);

    uint32_t acl_tx_before = m.acl_tx_count;
    mock_inject_peer_att(&m, h1, w_pdu, 3u + sjlen, 27u);
    drain_engine(ctx);

    /* Must emit: [6] Write Response (0x13), then [7] Handle Value Notification (0x1B) on 0x000E! */
    TEST_CHECK(m.att_tx_count == 8u, "Samsung Write must yield WriteRsp + Notify without CCCD");
    TEST_CHECK(m.att_tx_pdus[6].len == 1u && m.att_tx_pdus[6].data[0] == ICCOA_ATT_OP_WRITE_RSP,
               "Write Response (0x13) must precede Notify");
    TEST_CHECK(m.att_tx_pdus[7].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF &&
               iccoa_rd_le16(m.att_tx_pdus[7].data + 1u) == ICCOA_BLE_HDL_UNION_TX_VAL,
               "Handle Value Notification (0x1B) on ...9102 missing");
    /* Verify ACL TX was properly fragmented into multiple <=27B packets! */
    TEST_CHECK((m.acl_tx_count - acl_tx_before) >= 6u, "Large Notify must fragment over 27B ACL MTU");

    char ntf_json[512];
    size_t ntf_jlen = m.att_tx_pdus[7].len - 3u;
    memcpy(ntf_json, m.att_tx_pdus[7].data + 3u, ntf_jlen);
    ntf_json[ntf_jlen] = '\0';
    TEST_CHECK(strstr(ntf_json, "\"name\":\"VW Touareg\"") != NULL, "JSON name missing");
    TEST_CHECK(strstr(ntf_json, "\"ssid\":\"MIB3_Touareg_5G\"") != NULL, "JSON ssid missing");
    TEST_CHECK(strstr(ntf_json, "\"psk\":\"Pass12345678\"") != NULL, "JSON psk missing");
    TEST_CHECK(strstr(ntf_json, "\"mac\":\"aa:bb:cc:dd:ee:ff\"") != NULL, "JSON mac missing");
    TEST_CHECK(strstr(ntf_json, "\"freq\":5745") != NULL, "JSON freq missing");
    TEST_CHECK(strstr(ntf_json, "\"port\":\"57209\"") != NULL, "JSON port MUST be quoted string");
    TEST_CHECK(strstr(ntf_json, "\"type\":1002") != NULL, "JSON type=1002 missing");

    /* Verify upper-layer callbacks & unescaped pinCodeOrAuthentication */
    TEST_CHECK(rec.client_calls == 1 && rec.notify_calls == 1, "callbacks count mismatch");
    TEST_CHECK(strcmp(rec.last_client.id, "a1b2c3d4e5f6") == 0, "client id mismatch");
    TEST_CHECK(strcmp(rec.last_client.model, "SM-S9480") == 0, "client model mismatch");
    TEST_CHECK(strcmp(rec.last_client.pin_or_auth, "{\"pin\":\"123456\",\"ver\":1}") == 0,
               "escaped pinCodeOrAuthentication unescape mismatch");
    TEST_CHECK(!rec.last_client.cccd_written, "Samsung cccd_written must be false");

    /* Disconnect Samsung -> must automatically resume BLE advertising! */
    mock_inject_disconnect(&m, h1, 0x13u);
    drain_engine(ctx);
    TEST_CHECK(rec.disc_calls == 1 && rec.last_disc_reason == 0x13u, "disconnect cb mismatch");
    TEST_CHECK(m.adv_enabled, "advertising must auto-resume after BLE disconnect");

    /* --- Session 2: Xiaomi/OPPO/vivo (Writes CCCD 0x2902 + Write Command 0x52) --- */
    const uint16_t h2 = 0x0041u;
    mock_inject_le_connect(&m, h2);
    drain_engine(ctx);

    uint8_t mtu2[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0xF7, 0x00 }; /* 247 B */
    mock_inject_peer_att(&m, h2, mtu2, sizeof(mtu2), 27u);
    drain_engine(ctx);

    /* Write CCCD 0x2902 = 0x0001 */
    uint8_t cccd_wr[5] = { ICCOA_ATT_OP_WRITE_REQ, 0x0F, 0x00, 0x01, 0x00 };
    mock_inject_peer_att(&m, h2, cccd_wr, sizeof(cccd_wr), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_pdus[m.att_tx_count - 1u].data[0] == ICCOA_ATT_OP_WRITE_RSP,
               "CCCD 0x2902 write must return Write Rsp");

    /* Write Command (0x52, no WriteRsp) to ...9101 with matching default 6-digit PIN "123456" */
    const char *mi_json = "{\"id\":\"mi1234\",\"model\":\"Xiaomi 15\",\"name\":\"Mi15\",\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
    uint8_t wcmd[256];
    wcmd[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wcmd + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wcmd + 3u, mi_json, strlen(mi_json));
    uint32_t before_mi = m.att_tx_count;
    mock_inject_peer_att(&m, h2, wcmd, 3u + strlen(mi_json), 27u);
    drain_engine(ctx);

    TEST_CHECK(m.att_tx_count == before_mi + 1u, "Write Cmd (0x52) must emit ONLY Notify (no WriteRsp)");
    TEST_CHECK(m.att_tx_pdus[before_mi].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF, "Notify opcode expected");
    TEST_CHECK(rec.last_client.cccd_written, "Xiaomi/OPPO cccd_written must be true");
    TEST_CHECK(strcmp(rec.last_client.pin_or_auth, "123456") == 0, "Xiaomi 6-digit PIN mismatch");

    /* --- Session 3: Small Default MTU=23 Long Write (Prepare/Execute) + Custom PIN "654321" + Chunked Notify --- */
    mock_inject_disconnect(&m, h2, 0x13u);
    drain_engine(ctx);
    iccoa_ble_wifi_creds_t w_custom = cfg.wifi;
    snprintf(w_custom.wifi_pin, sizeof(w_custom.wifi_pin), "654321");
    TEST_CHECK(iccoa_ble_hci_update_wifi_creds(ctx, &w_custom) == ICCOA_OK, "custom wifi_pin update failed");
    const uint16_t h3 = 0x0042u;
    mock_inject_le_connect(&m, h3);
    drain_engine(ctx);
    /* Stay at default MTU=23: send Prepare Write in 18B chunks + Execute Write */
    const char *oppo_json = "{\"id\":\"op99\",\"model\":\"Find X8\",\"pinCodeOrAuthentication\":\"654321\",\"band\":1,\"type\":1002}";
    size_t olen = strlen(oppo_json);
    for (size_t off = 0u; off < olen; off += 18u) {
        size_t ck = ICCOA_MIN(olen - off, 18u);
        uint8_t pw[32];
        pw[0] = ICCOA_ATT_OP_PREP_WRITE_REQ;
        iccoa_wr_le16(pw + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        iccoa_wr_le16(pw + 3u, (uint16_t)off);
        memcpy(pw + 5u, oppo_json + off, ck);
        mock_inject_peer_att(&m, h3, pw, 5u + ck, 27u);
    }
    uint8_t exec_req[2] = { ICCOA_ATT_OP_EXEC_WRITE_REQ, 0x01u };
    mock_inject_peer_att(&m, h3, exec_req, sizeof(exec_req), 27u);
    uint32_t before_exec = m.att_tx_count;
    drain_engine(ctx);

    /* Reassemble chunked 0x1B Notifications (each <= 20B payload under MTU=23) */
    char chunked_json[512];
    size_t cj_pos = 0u;
    uint32_t ntf_chunks = 0u;
    for (uint32_t i = before_exec; i < m.att_tx_count; i++) {
        if (m.att_tx_pdus[i].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF) {
            size_t plen = m.att_tx_pdus[i].len - 3u;
            TEST_CHECK(plen <= 20u, "MTU=23 Notify chunk must be <= 20 B");
            memcpy(chunked_json + cj_pos, m.att_tx_pdus[i].data + 3u, plen);
            cj_pos += plen;
            ntf_chunks++;
        }
    }
    chunked_json[cj_pos] = '\0';
    TEST_CHECK(ntf_chunks >= 5u, "MTU=23 must auto-chunk Server Info JSON");
    TEST_CHECK(strcmp(chunked_json, rec.last_server_json) == 0, "Chunked Notify reassembly mismatch");
    TEST_CHECK(strcmp(rec.last_client.model, "Find X8") == 0, "Long Write client model mismatch");

    iccoa_ble_hci_destroy(ctx);
}

static void test_pause_resume_and_shutdown_protection(void) {
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "init failed");
    TEST_CHECK(m.adv_enabled, "adv must be ON initially");

    /* 1. Pause (e.g. CarPlay / HiCar active) -> immediate LE_Set_Adv_Enable(0) */
    uint32_t dis_before = m.adv_disable_calls;
    TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, true) == ICCOA_OK, "pause failed");
    TEST_CHECK(!m.adv_enabled && m.adv_disable_calls == dis_before + 1u,
               "pause must immediately send LE_Set_Adv_Enable(0)");

    /* Simulate disconnect while paused -> MUST NOT auto-resume advertising! */
    mock_inject_le_connect(&m, 0x0050u);
    drain_engine(ctx);
    uint32_t en_before = m.adv_enable_calls;
    mock_inject_disconnect(&m, 0x0050u, 0x13u);
    drain_engine(ctx);
    TEST_CHECK(!m.adv_enabled && m.adv_enable_calls == en_before,
               "must NOT auto-resume advertising while paused");

    /* 2. Resume -> LE_Set_Adv_Enable(1) */
    TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, false) == ICCOA_OK, "resume failed");
    TEST_CHECK(m.adv_enabled && m.adv_enable_calls == en_before + 1u,
               "resume must re-enable advertising");

    /* 3. Shutdown while connected -> Disconnect + LE_Set_Adv_Enable(0) + HCI_Reset (0x0C03)! */
    mock_inject_le_connect(&m, 0x0051u);
    drain_engine(ctx);
    uint32_t resets_before = m.reset_count;
    uint32_t disc_before   = m.disconnect_calls;
    uint32_t adv0_before   = m.adv_disable_calls;
    TEST_CHECK(iccoa_ble_hci_shutdown(ctx) == ICCOA_OK, "shutdown failed");
    TEST_CHECK(m.disconnect_calls == disc_before + 1u, "shutdown must disconnect active BLE peer");
    TEST_CHECK(m.adv_disable_calls == adv0_before + 1u && !m.adv_enabled,
               "shutdown must send LE_Set_Adv_Enable(0)");
    TEST_CHECK(m.reset_count == resets_before + 1u,
               "shutdown must issue HCI_Reset (0x0C03) for standby radio silence");

    iccoa_ble_hci_destroy(ctx);
}

static void test_rom_ver0_ext_override_and_worker_thread(void) {
    /* 1. Write embedded firmware to a temporary override file and test rom_ver=0 (chip_id=1, 14,012 B -> 56 frags) */
    const char *tmp_fw = "build/host/test_rtl8761b_override.bin";
    FILE *fp = fopen(tmp_fw, "wb");
    TEST_CHECK(fp != NULL, "failed to create temp override fw file");
    TEST_CHECK(fwrite(iccoa_rtl8761b_fw_data, 1, sizeof(iccoa_rtl8761b_fw_data), fp) ==
               sizeof(iccoa_rtl8761b_fw_data), "failed to write temp override fw");
    fclose(fp);

    mock_rtl_ctrl_t m;
    mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_ROM, 0u /* rom_ver=0 -> chip_id=1 */);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.fw_override_path, sizeof(cfg.fw_override_path), "%s", tmp_fw);
    cfg.cfg_override_path[0] = '\0';

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(ctx != NULL, "create failed");
    TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "rom_ver=0 external override init failed");

    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.fw_patched_this_boot && st.fw_used_external_file,
               "must load external override fw when present & valid");
    /* 14,012 / 252 = 55 full + 152B tail = 56 fragments; tail idx = 55 | 0x80 = 0xB7 */
    TEST_CHECK(m.dl_frag_count == 56u && m.dl_len == 14012u, "rom_ver=0 patch must be 14,012B / 56 frags");
    TEST_CHECK(m.dl_indices[55] == (55u | 0x80u), "rom_ver=0 tail index must be 0xB7");
    TEST_CHECK(st.lmp_subver_active == 0x64CDu, "rom_ver=0 upgrade must reach 0x64CD");

    /* 2. Background worker thread start / stop + concurrent control cmds (poll_rx != NULL & NULL) */
    TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "worker start failed");
    iccoa_ble_wifi_creds_t w = cfg.wifi;
    for (int i = 0; i < 20; i++) {
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, (i & 1) != 0) == ICCOA_OK,
                   "concurrent set_adv_paused must never timeout / lose 0x0E");
        snprintf(w.ssid, sizeof(w.ssid), "VW_5G_%d", i);
        TEST_CHECK(iccoa_ble_hci_update_wifi_creds(ctx, &w) == ICCOA_OK,
                   "concurrent update_wifi_creds must never timeout / lose 0x0E");
    }
    iccoa_ble_hci_stop(ctx);
    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);

    /* 3. Same concurrency test with poll_rx == NULL transport */
    mock_init(&m, 0x64CDu, 1u);
    iccoa_hci_transport_t t_nopoll = { &g_mock_ops_nopoll, &m };
    ctx = iccoa_ble_hci_create(t_nopoll, &cfg, NULL);
    TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "nopoll init failed");
    TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "nopoll worker start failed");
    for (int i = 0; i < 20; i++) {
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, (i & 1) != 0) == ICCOA_OK,
                   "nopoll concurrent set_adv_paused must never timeout / lose 0x0E");
    }
    iccoa_ble_hci_stop(ctx);
    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);
    (void)remove(tmp_fw);
}

static void test_p0_regressions_bssid_privacy_hotplug_adv_retry_race(void) {
    /* 1. [P0-2] S26U BSSID fallback: default, empty "", and all-zero "00:00:00:00:00:00"
     *    MUST normalize to "02:00:00:00:00:00" so S26U skips setBssid() cleanly! */
    iccoa_ble_hci_config_t def_cfg;
    iccoa_ble_hci_config_init_defaults(&def_cfg);
    TEST_CHECK(strcmp(def_cfg.wifi.bssid, "02:00:00:00:00:00") == 0,
               "default bssid must be 02:00:00:00:00:00");

    iccoa_ble_wifi_creds_t w = def_cfg.wifi;
    char jbuf[512];
    w.bssid[0] = '\0';
    TEST_CHECK(iccoa_ble_build_server_info_json(&w, jbuf, sizeof(jbuf)) > 0, "empty bssid JSON failed");
    TEST_CHECK(strstr(jbuf, "\"mac\":\"02:00:00:00:00:00\"") != NULL,
               "empty bssid must fall back to 02:00:00:00:00:00");
    snprintf(w.bssid, sizeof(w.bssid), "00:00:00:00:00:00");
    TEST_CHECK(iccoa_ble_build_server_info_json(&w, jbuf, sizeof(jbuf)) > 0, "zero bssid JSON failed");
    TEST_CHECK(strstr(jbuf, "\"mac\":\"02:00:00:00:00:00\"") != NULL,
               "all-zero bssid must normalize to 02:00:00:00:00:00");

    /* 2. [P0-1] Privacy guard: Notify log must NEVER write plaintext PSK to log file */
    const char *tmp_log = "build/host/test_ble_privacy.log";
    const char *secret_psk = "UltraSecretWPA2Key98765";
    (void)remove(tmp_log);
    iccoa_log_init(tmp_log, ICCOA_LOG_INFO, false);
    {
        mock_rtl_ctrl_t mp;
        mock_init(&mp, 0x64CDu, 1u);
        iccoa_ble_hci_config_t pcfg;
        iccoa_ble_hci_config_init_defaults(&pcfg);
        snprintf(pcfg.wifi.psk, sizeof(pcfg.wifi.psk), "%s", secret_psk);
        iccoa_ble_hci_t *pctx = iccoa_ble_hci_create(mock_as_transport(&mp), &pcfg, NULL);
        TEST_CHECK(iccoa_ble_hci_init(pctx) == ICCOA_OK, "privacy test init failed");
        mock_inject_le_connect(&mp, 0x0060u);
        drain_engine(pctx);
        const char *cli = "{\"id\":\"s26\",\"model\":\"SM-S9480\",\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
        uint8_t wp[256];
        wp[0] = ICCOA_ATT_OP_WRITE_CMD;
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, cli, strlen(cli));
        mock_inject_peer_att(&mp, 0x0060u, wp, 3u + strlen(cli), 27u);
        drain_engine(pctx);
        iccoa_ble_hci_destroy(pctx);
        mock_destroy(&mp);
    }
    iccoa_log_close();
    FILE *lfp = fopen(tmp_log, "rb");
    TEST_CHECK(lfp != NULL, "privacy log file not created");
    char log_buf[16384];
    size_t lgot = fread(log_buf, 1, sizeof(log_buf) - 1u, lfp);
    fclose(lfp);
    log_buf[lgot] = '\0';
    (void)remove(tmp_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
    TEST_CHECK(strstr(log_buf, secret_psk) == NULL, "plaintext PSK leaked into log!");
    TEST_CHECK(strstr(log_buf, "psk_len=23") != NULL, "sanitized psk_len=23 missing from log");

    /* 3. [P0-3] ADV programming & ADV enable failure must leave initialized==false and retry */
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);
    m.fail_adv_data_once   = 1u;
    m.fail_adv_enable_once = 1u;

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    cfg.fw_override_path[0]  = '\0';
    cfg.cfg_override_path[0] = '\0';

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
    TEST_CHECK(ctx != NULL, "create failed");

    /* Attempt 1: LE_Set_Adv_Data fails -> initialized MUST stay false */
    TEST_CHECK(iccoa_ble_hci_init(ctx) != ICCOA_OK, "init must fail when Adv_Data fails");
    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(!st.initialized && !st.adv_enabled, "initialized must remain false on Adv_Data fail");

    /* Attempt 2: LE_Set_Adv_Enable(1) fails -> initialized MUST stay false */
    TEST_CHECK(iccoa_ble_hci_init(ctx) != ICCOA_OK, "init must fail when Adv_Enable fails");
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(!st.initialized && !st.adv_enabled, "initialized must remain false on Adv_Enable fail");

    /* Attempt 3 via background worker: retries cleanly and succeeds! */
    TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "worker start failed");
    for (int i = 0; i < 40; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.initialized && st.adv_enabled) break;
        iccoa_sleep_ms(25u);
    }
    TEST_CHECK(st.initialized && st.adv_enabled, "worker failed to retry init after ADV failures");

    /* 4. [P0-4] Runtime USB hot-unplug + cold-boot replug (0x8761 -> 0x64CD) & stale queue purge */
    mock_lock(&m.mu);
    mock_inject_le_connect(&m, 0x0070u);
    /* Write CCCD=1 and start a partial Prepare Write (dirty session state) before sudden unplug! */
    uint8_t cccd_wr[5] = { ICCOA_ATT_OP_WRITE_REQ, 0x0F, 0x00, 0x01, 0x00 };
    mock_inject_peer_att(&m, 0x0070u, cccd_wr, sizeof(cccd_wr), 27u);
    uint8_t stale_pw[10] = { ICCOA_ATT_OP_PREP_WRITE_REQ, 0x0C, 0x00, 0x00, 0x00, '{', '"', 'x', '"', ':' };
    mock_inject_peer_att(&m, 0x0070u, stale_pw, sizeof(stale_pw), 27u);
    mock_unlock(&m.mu);
    iccoa_sleep_ms(40u);
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.connected && st.union_cccd == 0x0001u, "pre-unplug dirty session not established");

    /* Sudden USB unplug! */
    mock_lock(&m.mu);
    m.ready = false;
    m.evt_h = m.evt_t = m.evt_n = 0u;
    m.arx_h = m.arx_t = m.arx_n = 0u;
    m.att_tx_count = 0u;
    mock_unlock(&m.mu);
    for (int i = 0; i < 40; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (!st.initialized && !st.connected && st.union_cccd == 0u) break;
        iccoa_sleep_ms(25u);
    }
    TEST_CHECK(!st.initialized && !st.connected && st.union_cccd == 0u,
               "unplug must reset initialized/connected/union_cccd cleanly");

    /* Cold-boot dongle replug (0x8761 bare ROM!) -> worker MUST re-run btrtl 0x8761->0x64CD! */
    mock_lock(&m.mu);
    m.lmp_subver = ICCOA_RTL_LMP_SUBVER_8761_ROM;
    m.dl_frag_count = 0u;
    m.dl_len = 0u;
    m.ready = true;
    mock_unlock(&m.mu);
    for (int i = 0; i < 60; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.initialized && st.adv_enabled && st.fw_patched_this_boot) break;
        iccoa_sleep_ms(25u);
    }
    TEST_CHECK(st.initialized && st.adv_enabled && st.fw_patched_this_boot &&
               st.lmp_subver_active == 0x64CDu && st.fw_frags_sent == 81u && st.union_cccd == 0u,
               "hot-replug must re-run btrtl 0x8761->0x64CD and restore clean ADV");

    /* 5. [P0-5] Concurrent set_adv_paused(true) racing against 0x05 disconnect auto-resume */
    mock_lock(&m.mu);
    m.adv_cmd_delay_ms = 2u; /* Widen HCI ADV window to stress adv_lock serialization */
    mock_unlock(&m.mu);
    for (int iter = 0; iter < 15; iter++) {
        uint16_t ch = (uint16_t)(0x0080u + (uint16_t)iter);
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, false) == ICCOA_OK, "unpause failed");
        mock_lock(&m.mu);
        mock_inject_le_connect(&m, ch);
        mock_unlock(&m.mu);
        for (int w_i = 0; w_i < 30; w_i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.connected && st.conn_handle == ch) break;
            iccoa_sleep_ms(2u);
        }
        /* Fire 0x05 disconnect into worker thread AND immediately call set_adv_paused(true) */
        mock_lock(&m.mu);
        mock_inject_disconnect(&m, ch, 0x13u);
        mock_unlock(&m.mu);
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, true) == ICCOA_OK,
                   "racing set_adv_paused(true) must succeed without 0x0C/timeout");
        /* Wait for worker to actually process 0x05 disconnect + adv_lock tail before next iter; ADV MUST stay OFF! */
        for (int w_d = 0; w_d < 50; w_d++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (!st.connected) break;
            iccoa_sleep_ms(2u);
        }
        iccoa_sleep_ms(5u);
        mock_lock(&m.mu);
        bool hw_adv_on = m.adv_enabled;
        mock_unlock(&m.mu);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(!st.connected && !hw_adv_on && !st.adv_enabled && st.adv_paused,
                   "racing 0x05 disconnect MUST NOT re-enable ADV after set_adv_paused(true)");
    }

    iccoa_ble_hci_stop(ctx);
    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);
}

/* ============================================================================
 * v2.0.1 Shared BT Hub Proxy Mode Unit Tests
 * ============================================================================ */

static test_sock_t test_udp_bind_loopback(uint16_t port, uint16_t *out_port) {
#ifdef _WIN32
    static bool wsa_ok = false;
    if (!wsa_ok) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
        wsa_ok = true;
    }
#endif
    test_sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == TEST_INVALID_SOCK) return TEST_INVALID_SOCK;
#ifdef _WIN32
    u_long nb = 1u;
    (void)ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family      = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port        = htons(port);
    if (bind(s, (const struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
        return TEST_INVALID_SOCK;
    }
    struct sockaddr_in act;
    memset(&act, 0, sizeof(act));
    socklen_t alen = (socklen_t)sizeof(act);
    if (getsockname(s, (struct sockaddr *)&act, &alen) == 0 && out_port) {
        *out_port = ntohs(act.sin_port);
    }
    return s;
}

static void test_udp_close(test_sock_t *s) {
    if (s && *s != TEST_INVALID_SOCK) {
#ifdef _WIN32
        closesocket(*s);
#else
        close(*s);
#endif
        *s = TEST_INVALID_SOCK;
    }
}

static int test_udp_recv_wait(test_sock_t s, char *buf, size_t cap,
                              uint16_t *out_src_port, uint32_t timeout_ms) {
    uint64_t dl = iccoa_monotonic_ms() + timeout_ms;
    for (;;) {
        struct sockaddr_in from;
        memset(&from, 0, sizeof(from));
        socklen_t flen = (socklen_t)sizeof(from);
#ifdef _WIN32
        int n = recvfrom(s, buf, (int)(cap - 1u), 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            buf[n] = '\0';
            if (out_src_port) *out_src_port = ntohs(from.sin_port);
            return n;
        }
#else
        ssize_t n = recvfrom(s, buf, cap - 1u, 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            buf[n] = '\0';
            if (out_src_port) *out_src_port = ntohs(from.sin_port);
            return (int)n;
        }
#endif
        if (iccoa_monotonic_ms() >= dl) {
            return 0;
        }
        iccoa_sleep_ms(5u);
    }
}

static bool test_udp_send_loopback(test_sock_t s, uint16_t dst_port, const char *msg) {
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port        = htons(dst_port);
    size_t len = strlen(msg);
#ifdef _WIN32
    return sendto(s, msg, (int)len, 0, (const struct sockaddr *)&dst, (int)sizeof(dst)) == (int)len;
#else
    return sendto(s, msg, len, 0, (const struct sockaddr *)&dst, (socklen_t)sizeof(dst)) == (ssize_t)len;
#endif
}

static bool test_write_hub_port_file(const char *path, uint16_t port, int pid,
                                     uint64_t ts_sec, const char *bt_mac) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    if (bt_mac) {
        fprintf(fp, "port=%u\npid=%d\nts=%llu\nbt_mac=%s\n",
                (unsigned)port, pid, (unsigned long long)ts_sec, bt_mac);
    } else {
        fprintf(fp, "port=%u\npid=%d\nts=%llu\n",
                (unsigned)port, pid, (unsigned long long)ts_sec);
    }
    fclose(fp);
    return true;
}

static void test_bt_hub_probe_and_json_codec(void) {
    const char *port_file = "build/host/test_bt_hub_probe.port";
    (void)remove(port_file);

    iccoa_ble_hub_info_t info;
    TEST_CHECK(!iccoa_ble_hub_probe(port_file, 1700000000ULL, 8u, &info),
               "missing hub file must return false");

    /* Exact TTL boundary: ts == now - 8 -> alive; ts == now - 9 -> expired */
    TEST_CHECK(test_write_hub_port_file(port_file, 50441u, 9876, 1700000000ULL, "AA:BB:CC:DD:EE:FF"),
               "failed to write hub port file");
    TEST_CHECK(iccoa_ble_hub_probe(port_file, 1700000008ULL, 8u, &info),
               "hub ts within 8s must be alive");
    TEST_CHECK(info.alive && info.port == 50441u && info.pid == 9876 &&
               info.ts_epoch_sec == 1700000000ULL && info.has_bt_mac &&
               strcmp(info.bt_mac, "aa:bb:cc:dd:ee:ff") == 0,
               "parsed hub info fields mismatch");
    const uint8_t exp_lsb[6] = { 0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA };
    TEST_CHECK(memcmp(info.bt_mac_lsb, exp_lsb, 6u) == 0, "hub bt_mac_lsb byte order mismatch");

    TEST_CHECK(!iccoa_ble_hub_probe(port_file, 1700000009ULL, 8u, &info),
               "hub ts older than 8s must be treated as expired");

    /* Contested Hub file (omitted bt_mac= line) and all-zero 00:00:00:00:00:00 rejection */
    TEST_CHECK(test_write_hub_port_file(port_file, 50441u, 9876, 1700000000ULL, NULL),
               "failed to write contested hub port file without bt_mac");
    TEST_CHECK(iccoa_ble_hub_probe(port_file, 1700000001ULL, 8u, &info),
               "contested hub file without bt_mac must still probe alive");
    TEST_CHECK(info.alive && info.port == 50441u && !info.has_bt_mac,
               "contested hub file without bt_mac must report has_bt_mac=false");

    TEST_CHECK(test_write_hub_port_file(port_file, 50441u, 9876, 1700000000ULL, "00:00:00:00:00:00"),
               "failed to write all-zero bt_mac hub file");
    TEST_CHECK(iccoa_ble_hub_probe(port_file, 1700000001ULL, 8u, &info),
               "hub file with all-zero bt_mac must still probe alive");
    TEST_CHECK(info.alive && !info.has_bt_mac,
               "all-zero 00:00:00:00:00:00 bt_mac MUST be rejected (has_bt_mac=false)");

    /* Pure iccoa_sync JSON serializer with special characters & S26U BSSID/port guarantees */
    iccoa_ble_wifi_creds_t w;
    memset(&w, 0, sizeof(w));
    snprintf(w.car_name, sizeof(w.car_name), "VW \"Touareg\"\\CR7");
    snprintf(w.ssid, sizeof(w.ssid), "VW_5G_\"AP\"");
    snprintf(w.psk, sizeof(w.psk), "Pass\\Key\"99");
    snprintf(w.bssid, sizeof(w.bssid), "00:00:00:00:00:00");
    snprintf(w.ip, sizeof(w.ip), "10.174.189.1");
    w.port    = 57209u;
    w.channel = 36u;

    const uint8_t cid[6] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x12, 0x34 };
    char jbuf[1024];
    int jlen = iccoa_ble_hub_build_sync_json(&w, cid, true, 50442u, true, false, jbuf, sizeof(jbuf));
    TEST_CHECK(jlen > 0, "iccoa_sync JSON build failed");
    TEST_CHECK(strstr(jbuf, "\"cmd\":\"iccoa_sync\"") != NULL, "missing cmd");
    TEST_CHECK(strstr(jbuf, "\"reply_port\":50442") != NULL, "missing reply_port");
    TEST_CHECK(strstr(jbuf, "\"active\":1,\"paused\":0") != NULL, "missing active/paused");
    TEST_CHECK(strstr(jbuf, "\"ssid\":\"VW_5G_\\\"AP\\\"\"") != NULL, "ssid JSON escape failed");
    TEST_CHECK(strstr(jbuf, "\"psk\":\"Pass\\\\Key\\\"99\"") != NULL, "psk JSON escape failed");
    TEST_CHECK(strstr(jbuf, "\"bssid\":\"02:00:00:00:00:00\"") != NULL, "zero bssid must normalize");
    TEST_CHECK(strstr(jbuf, "\"ip\":\"10.174.189.1\"") != NULL, "missing ip");
    TEST_CHECK(strstr(jbuf, "\"port\":\"57209\"") != NULL, "port MUST be quoted string");
    TEST_CHECK(strstr(jbuf, "\"freq\":5180") != NULL, "ch36 must convert to 5180");
    TEST_CHECK(strstr(jbuf, "\"car_id\":\"deadbeef1234\"") != NULL, "car_id hex mismatch");
    TEST_CHECK(strstr(jbuf, "\"car_name\":\"VW \\\"Touareg\\\"\\\\CR7\"") != NULL, "car_name escape failed");
    TEST_CHECK(strstr(jbuf, "\"pin\":\"123456\"") != NULL, "default pin 123456 missing in iccoa_sync");

    snprintf(w.wifi_pin, sizeof(w.wifi_pin), "654321");
    jlen = iccoa_ble_hub_build_sync_json(&w, cid, true, 50442u, true, false, jbuf, sizeof(jbuf));
    TEST_CHECK(jlen > 0 && strstr(jbuf, "\"pin\":\"654321\"") != NULL, "custom pin 654321 missing in iccoa_sync");

    /* Pure Hub reply event JSON parser: ack & client_info */
    char evt[32], bt_mac[32], pin[64], peer_mac[32], cjson[512];
    bool ok = false, ready = false;
    const char *ack_s = "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"11:22:33:44:55:66\",\"ready\":1}";
    TEST_CHECK(iccoa_ble_hub_parse_event_json(ack_s, strlen(ack_s),
                                              evt, sizeof(evt), &ok, &ready,
                                              bt_mac, sizeof(bt_mac),
                                              pin, sizeof(pin),
                                              peer_mac, sizeof(peer_mac),
                                              cjson, sizeof(cjson)) == ICCOA_OK,
               "ack parse failed");
    TEST_CHECK(strcmp(evt, "ack") == 0 && ok && ready && strcmp(bt_mac, "11:22:33:44:55:66") == 0,
               "ack fields mismatch");

    const char *ci_s =
        "{\"evt\":\"client_info\",\"pin\":\"654321\",\"peer_bt_mac\":\"55:ee:dd:cc:bb:aa\","
        "\"client_json\":\"{\\\"id\\\":\\\"s26\\\",\\\"model\\\":\\\"SM-S9480\\\",\\\"band\\\":1,\\\"type\\\":1002}\"}";
    TEST_CHECK(iccoa_ble_hub_parse_event_json(ci_s, strlen(ci_s),
                                              evt, sizeof(evt), &ok, &ready,
                                              bt_mac, sizeof(bt_mac),
                                              pin, sizeof(pin),
                                              peer_mac, sizeof(peer_mac),
                                              cjson, sizeof(cjson)) == ICCOA_OK,
               "client_info parse failed");
    TEST_CHECK(strcmp(evt, "client_info") == 0 && strcmp(pin, "654321") == 0 &&
               strcmp(peer_mac, "55:ee:dd:cc:bb:aa") == 0 &&
               strstr(cjson, "\"model\":\"SM-S9480\"") != NULL,
               "client_info fields mismatch");

    (void)remove(port_file);
}

static void test_bt_hub_udp_proxy_handshake_client_info_and_privacy(void) {
    const char *port_file = "build/host/test_bt_hub_udp.port";
    const char *tmp_log   = "build/host/test_ble_hub_privacy.log";
    const char *secret_psk = "HubUltraSecretKey98765";
    (void)remove(port_file);
    (void)remove(tmp_log);

    uint16_t hub_port = 0u;
    test_sock_t hub_sock = test_udp_bind_loopback(0u, &hub_port);
    TEST_CHECK(hub_sock != TEST_INVALID_SOCK && hub_port != 0u, "mock hub udp bind failed");

    uint64_t now_sec = iccoa_time_ms() / 1000ULL;
    TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 2025, now_sec, "12:34:56:78:9A:BC"),
               "failed to write mock hub port file");

    /* Capture ALL logs including DEBUG to prove zero plaintext PSK ever hits log */
    iccoa_log_init(tmp_log, ICCOA_LOG_DEBUG, false);

    mock_rtl_ctrl_t m;
    mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_ROM, 1u);
    m.ready = false; /* Direct USB is NOT even attached; Hub mode must never call acquire/send_cmd! */

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.hub_port_file, sizeof(cfg.hub_port_file), "%s", port_file);
    cfg.hub_ttl_sec          = 8u;
    cfg.hub_sync_interval_ms = 250u; /* Fast heartbeat interval for deterministic test */
    cfg.hub_reply_port       = 0u;   /* Verify dynamic reply_port bind & JSON backfill */
    snprintf(cfg.wifi.car_name, sizeof(cfg.wifi.car_name), "VW_Touareg");
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_Touareg_5G");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "%s", secret_psk);
    snprintf(cfg.wifi.bssid, sizeof(cfg.wifi.bssid), "00:90:4c:11:22:33");
    snprintf(cfg.wifi.ip, sizeof(cfg.wifi.ip), "10.174.189.1");
    cfg.wifi.port     = 57209u;
    cfg.wifi.freq_mhz = 5180u;
    const uint8_t cid[6] = { 0xAB, 0xCD, 0xEF, 0x01, 0x23, 0x45 };
    cfg.has_car_id_override = true;
    memcpy(cfg.car_id, cid, 6u);

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_client_info = rec_on_client;
    cbs.user           = &rec;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_lifecycle_transport(&m), &cfg, &cbs);
    TEST_CHECK(ctx != NULL, "create failed");
    TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "worker start failed");

    /* 1. Receive initial iccoa_sync at mock Hub & verify zero direct USB touch */
    char pkt[2048];
    uint16_t src_port = 0u;
    int rlen = test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), &src_port, 1500u);
    TEST_CHECK(rlen > 0 && src_port != 0u, "mock hub did not receive initial iccoa_sync");
    TEST_CHECK(strstr(pkt, "\"cmd\":\"iccoa_sync\"") != NULL, "missing iccoa_sync cmd");
    char exp_rp[48];
    snprintf(exp_rp, sizeof(exp_rp), "\"reply_port\":%u", (unsigned)src_port);
    TEST_CHECK(strstr(pkt, exp_rp) != NULL, "reply_port mismatch with actual bound UDP port");
    TEST_CHECK(strstr(pkt, "\"active\":1,\"paused\":0") != NULL, "initial active/paused mismatch");
    TEST_CHECK(strstr(pkt, "\"ssid\":\"VW_Touareg_5G\"") != NULL, "ssid mismatch");
    TEST_CHECK(strstr(pkt, secret_psk) != NULL, "wire sync payload must contain psk");
    TEST_CHECK(strstr(pkt, "\"port\":\"57209\"") != NULL, "port must be string 57209");
    TEST_CHECK(strstr(pkt, "\"freq\":5180") != NULL, "freq must be 5180");
    TEST_CHECK(strstr(pkt, "\"car_id\":\"abcdef012345\"") != NULL, "car_id mismatch");
    TEST_CHECK(strstr(pkt, "\"car_name\":\"VW_Touareg\"") != NULL, "car_name mismatch");
    TEST_CHECK(strstr(pkt, "\"pin\":\"123456\"") != NULL, "iccoa_sync must carry default pin 123456");

    TEST_CHECK(m.acquire_calls == 0u && m.reset_count == 0u,
               "Hub mode MUST NEVER acquire or touch direct USB dongle!");

    /* 2. Mock Hub replies with ack -> updates bd_addr & hub_ready */
    const char *ack_msg = "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"AA:BB:CC:DD:EE:01\",\"ready\":1}";
    TEST_CHECK(test_udp_send_loopback(hub_sock, src_port, ack_msg), "failed to send ack");

    iccoa_ble_hci_stats_t st;
    for (int i = 0; i < 40; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.hub_ready && st.hub_acks_rx >= 1u) break;
        iccoa_sleep_ms(20u);
    }
    TEST_CHECK(st.active_mode == ICCOA_BLE_MODE_BT_HUB && st.hub_mode_active &&
               st.hub_ready && st.adv_enabled && st.hub_acks_rx >= 1u &&
               st.hub_reply_port == src_port && st.hub_port == hub_port,
               "hub ack state update failed");
    char bd_str[18];
    TEST_CHECK(iccoa_ble_hci_get_bd_addr(ctx, NULL, bd_str) &&
               strcmp(bd_str, "aa:bb:cc:dd:ee:01") == 0,
               "hub ack did not update bd_addr");

    /* 3. Pause + hot-update Wi-Fi creds -> immediately triggers iccoa_sync updates */
    TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, true) == ICCOA_OK, "hub pause failed");
    bool saw_paused = false;
    for (int i = 0; i < 10; i++) {
        if (test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), NULL, 400u) > 0 &&
            strstr(pkt, "\"paused\":1") != NULL) {
            saw_paused = true;
            break;
        }
    }
    TEST_CHECK(saw_paused, "set_adv_paused(true) did not emit iccoa_sync paused=1");

    iccoa_ble_wifi_creds_t w2 = cfg.wifi;
    snprintf(w2.ssid, sizeof(w2.ssid), "VW_Touareg_5G_Ch149");
    w2.freq_mhz = 5745u;
    TEST_CHECK(iccoa_ble_hci_update_wifi_creds(ctx, &w2) == ICCOA_OK, "hub cred update failed");
    bool saw_new_ssid = false;
    for (int i = 0; i < 10; i++) {
        if (test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), NULL, 400u) > 0 &&
            strstr(pkt, "VW_Touareg_5G_Ch149") != NULL && strstr(pkt, "\"freq\":5745") != NULL) {
            saw_new_ssid = true;
            break;
        }
    }
    TEST_CHECK(saw_new_ssid, "update_wifi_creds did not emit updated iccoa_sync");

    TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, false) == ICCOA_OK, "hub resume failed");

    /* 4. Mock Hub pushes client_info -> must fire original on_client_info callback seamlessly! */
    const char *ci_msg =
        "{\"evt\":\"client_info\",\"pin\":\"778899\",\"peer_bt_mac\":\"55:ee:dd:cc:bb:aa\","
        "\"client_json\":\"{\\\"id\\\":\\\"s26u_hub\\\",\\\"model\\\":\\\"SM-S9480\\\","
        "\\\"name\\\":\\\"Galaxy S26 Ultra\\\",\\\"pinCodeOrAuthentication\\\":\\\"778899\\\","
        "\\\"band\\\":1,\\\"type\\\":1002}\"}";
    TEST_CHECK(test_udp_send_loopback(hub_sock, src_port, ci_msg), "failed to send client_info");
    for (int i = 0; i < 40; i++) {
        if (rec.client_calls >= 1) break;
        iccoa_sleep_ms(20u);
    }
    TEST_CHECK(rec.client_calls == 1, "Hub client_info must trigger on_client_info callback");
    TEST_CHECK(strcmp(rec.last_client.id, "s26u_hub") == 0 &&
               strcmp(rec.last_client.model, "SM-S9480") == 0 &&
               strcmp(rec.last_client.pin_or_auth, "778899") == 0 &&
               strcmp(rec.last_client.mac, "55:ee:dd:cc:bb:aa") == 0,
               "Hub client_info parsed fields mismatch");
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.hub_client_infos_rx == 1u && st.client_writes_rx == 1u,
               "Hub client_info counters mismatch");

    /* 5. Shutdown in Hub mode -> must emit iccoa_unregister & NEVER HCI_Reset direct USB */
    /* Drain any queued periodic syncs before shutdown */
    while (test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), NULL, 10u) > 0) {}
    TEST_CHECK(iccoa_ble_hci_shutdown(ctx) == ICCOA_OK, "hub shutdown failed");
    bool saw_unreg = false;
    for (int i = 0; i < 10; i++) {
        if (test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), NULL, 400u) > 0 &&
            strstr(pkt, "\"cmd\":\"iccoa_unregister\"") != NULL) {
            saw_unreg = true;
            break;
        }
    }
    TEST_CHECK(saw_unreg, "shutdown() in Hub mode must send iccoa_unregister");
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.hub_unregisters_tx == 1u && !st.hub_mode_active && !st.initialized,
               "post-shutdown hub stats mismatch");
    TEST_CHECK(m.acquire_calls == 0u && m.release_calls == 1u && m.reset_count == 0u,
               "Hub-only lifecycle must never acquire/reset direct USB, and must invoke idempotent release() once on entry");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);
    test_udp_close(&hub_sock);
    (void)remove(port_file);

    /* 6. Privacy audit: log MUST contain zero plaintext PSK even at DEBUG level */
    iccoa_log_close();
    FILE *lfp = fopen(tmp_log, "rb");
    TEST_CHECK(lfp != NULL, "hub privacy log not created");
    char lbuf[32768];
    size_t lgot = fread(lbuf, 1, sizeof(lbuf) - 1u, lfp);
    fclose(lfp);
    lbuf[lgot] = '\0';
    (void)remove(tmp_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
    TEST_CHECK(strstr(lbuf, secret_psk) == NULL, "Hub mode leaked plaintext PSK into log!");
    TEST_CHECK(strstr(lbuf, "psk_len=22") != NULL, "Sanitized psk_len=22 missing from Hub log");
}

static void test_bt_hub_dynamic_yield_and_offline_fallback_to_direct_usb(void) {
    const char *port_file = "build/host/test_bt_hub_switch.port";
    (void)remove(port_file);

    uint16_t hub_port = 0u;
    test_sock_t hub_sock = test_udp_bind_loopback(0u, &hub_port);
    TEST_CHECK(hub_sock != TEST_INVALID_SOCK && hub_port != 0u, "mock hub udp bind failed");

    mock_rtl_ctrl_t m;
    mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_ROM, 1u);
    m.ready    = false;
    m.attached = false;

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.hub_port_file, sizeof(cfg.hub_port_file), "%s", port_file);
    cfg.hub_ttl_sec          = 8u;
    cfg.hub_sync_interval_ms = 500u;
    cfg.hub_reply_port       = 0u;
    cfg.fw_override_path[0]  = '\0';
    cfg.cfg_override_path[0] = '\0';

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_lifecycle_transport(&m), &cfg, NULL);
    TEST_CHECK(ctx != NULL, "create failed");
    TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "worker start failed");

    /* Phase 1: Hub absent -> must start in Standalone Direct USB mode (0x8761 -> 0x64CD + ADV ON) */
    iccoa_ble_hci_stats_t st;
    for (int i = 0; i < 60; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB && st.adv_enabled) break;
        iccoa_sleep_ms(25u);
    }
    TEST_CHECK(st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB &&
               !st.hub_mode_active && st.adv_enabled && st.lmp_subver_active == 0x64CDu,
               "Phase 1: standalone Direct USB startup failed");
    mock_lock(&m.mu);
    uint32_t acq1 = m.acquire_calls;
    uint32_t rel1 = m.release_calls;
    bool att1     = m.attached;
    mock_unlock(&m.mu);
    TEST_CHECK(acq1 == 1u && rel1 == 0u && att1, "Phase 1: direct USB must be acquired once");

    /* Phase 2: touareg_hicard v2.0 BT Hub comes online -> MUST release direct USB & switch to Hub! */
    uint64_t now_sec = iccoa_time_ms() / 1000ULL;
    TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 3030, now_sec, "11:22:33:44:55:66"),
               "failed to write hub file for Phase 2");

    char pkt[2048];
    uint16_t src_port = 0u;
    int rlen = test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), &src_port, 1500u);
    TEST_CHECK(rlen > 0 && strstr(pkt, "\"cmd\":\"iccoa_sync\"") != NULL,
               "Phase 2: engine did not yield to Hub and send iccoa_sync");
    TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                      "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"11:22:33:44:55:66\",\"ready\":1}"),
               "Phase 2: ack send failed");

    for (int i = 0; i < 40; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.active_mode == ICCOA_BLE_MODE_BT_HUB && st.hub_ready) break;
        iccoa_sleep_ms(25u);
    }
    mock_lock(&m.mu);
    uint32_t rel2 = m.release_calls;
    bool att2     = m.attached;
    bool adv2     = m.adv_enabled;
    mock_unlock(&m.mu);
    TEST_CHECK(st.active_mode == ICCOA_BLE_MODE_BT_HUB && st.hub_mode_active && st.hub_ready &&
               st.mode_switches >= 1u,
               "Phase 2: Hub mode transition failed");
    TEST_CHECK(rel2 == 1u && !att2 && !adv2,
               "Phase 2: direct USB MUST be gracefully stopped & released (zero EBUSY)");

    /* Phase 3: Hub heartbeat expires (> 8s) -> MUST automatically fall back to Direct USB (warm 0x64CD)! */
    TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 3030, now_sec - 20ULL, "11:22:33:44:55:66"),
               "failed to write expired hub file for Phase 3");

    for (int i = 0; i < 60; i++) {
        iccoa_ble_hci_get_stats(ctx, &st);
        if (st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB && st.adv_enabled) break;
        iccoa_sleep_ms(25u);
    }
    mock_lock(&m.mu);
    uint32_t acq3 = m.acquire_calls;
    bool att3     = m.attached;
    bool adv3     = m.adv_enabled;
    mock_unlock(&m.mu);
    TEST_CHECK(st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB &&
               !st.hub_mode_active && st.adv_enabled && !st.fw_patched_this_boot &&
               st.lmp_subver_active == 0x64CDu && st.mode_switches >= 2u,
               "Phase 3: automatic fallback to Direct USB (0x64CD warm skip) failed");
    TEST_CHECK(acq3 == 2u && att3 && adv3,
               "Phase 3: direct USB must be cleanly re-acquired and advertising");

    /* Phase 4: Shutdown in fallen-back Direct USB mode -> must still issue HCI_Reset! */
    mock_lock(&m.mu);
    uint32_t resets_before = m.reset_count;
    mock_unlock(&m.mu);
    TEST_CHECK(iccoa_ble_hci_shutdown(ctx) == ICCOA_OK, "Phase 4: direct shutdown failed");
    mock_lock(&m.mu);
    uint32_t resets_after = m.reset_count;
    mock_unlock(&m.mu);
    TEST_CHECK(resets_after == resets_before + 1u,
               "Phase 4: direct mode shutdown must issue HCI_Reset (0x0C03)");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);
    test_udp_close(&hub_sock);
    (void)remove(port_file);
}

static void test_bt_hub_cold_release_and_contested_startup_handover(void) {
    const char *port_file = "build/host/test_bt_hub_contested.port";
    (void)remove(port_file);

    uint16_t hub_port = 0u;
    test_sock_t hub_sock = test_udp_bind_loopback(0u, &hub_port);
    TEST_CHECK(hub_sock != TEST_INVALID_SOCK && hub_port != 0u, "mock hub udp bind failed");

    /* ------------------------------------------------------------------
     * Part A: Cold start from NONE state seeing Hub -> MUST unconditionally
     *         invoke idempotent release() even when transport_acquired==false
     *         (defends against any pre-opened USB handle leak), and MUST reject
     *         all-zero 00:00:00:00:00:00 MAC until real MAC arrives.
     * ------------------------------------------------------------------ */
    {
        uint64_t now_sec = iccoa_time_ms() / 1000ULL;
        TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 4040, now_sec, NULL),
                   "Part A: failed to write contested hub file (no bt_mac)");

        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);
        /* Simulate a pre-attached USB handle even though engine starts in NONE/!acquired */
        m.attached = true;
        m.ready    = true;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.hub_port_file, sizeof(cfg.hub_port_file), "%s", port_file);
        cfg.hub_ttl_sec          = 8u;
        cfg.hub_sync_interval_ms = 500u;
        cfg.hub_reply_port       = 0u;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_lifecycle_transport(&m), &cfg, NULL);
        TEST_CHECK(ctx != NULL, "Part A: create failed");
        TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "Part A: worker start failed");

        char pkt[2048];
        uint16_t src_port = 0u;
        int rlen = test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), &src_port, 1500u);
        TEST_CHECK(rlen > 0 && src_port != 0u && strstr(pkt, "\"cmd\":\"iccoa_sync\"") != NULL,
                   "Part A: did not enter Hub mode and emit iccoa_sync");

        mock_lock(&m.mu);
        uint32_t acq_a = m.acquire_calls;
        uint32_t rel_a = m.release_calls;
        bool     att_a = m.attached;
        uint32_t rst_a = m.reset_count;
        mock_unlock(&m.mu);
        TEST_CHECK(acq_a == 0u && rel_a == 1u && !att_a && rst_a == 0u,
                   "Part A: NONE-state Hub entry MUST unconditionally call release() without acquire/reset");

        /* Contested Hub sends ready=0 + all-zero MAC -> must NOT pollute bd_addr_lsb */
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                          "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"00:00:00:00:00:00\",\"ready\":0}"),
                   "Part A: failed to send zero-MAC ack");
        iccoa_ble_hci_stats_t st;
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.hub_acks_rx >= 1u) break;
            iccoa_sleep_ms(20u);
        }
        char bd_str[18];
        TEST_CHECK(st.hub_mode_active && st.hub_acks_rx >= 1u && !st.hub_ready && !st.adv_enabled,
                   "Part A: ready=0 ack must keep hub_ready=false and adv_enabled=false");
        TEST_CHECK(!iccoa_ble_hci_get_bd_addr(ctx, NULL, bd_str),
                   "Part A: all-zero 00:00:00:00:00:00 MAC MUST NOT mark has_bd_addr=true");

        /* Hub takes over dongle and pushes ready=1 + real MAC */
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                          "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"66:55:44:33:22:11\",\"ready\":1}"),
                   "Part A: failed to send ready=1 real-MAC ack");
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.hub_ready && st.adv_enabled) break;
            iccoa_sleep_ms(20u);
        }
        TEST_CHECK(st.hub_ready && st.adv_enabled, "Part A: ready=1 ack did not activate Hub mode");
        TEST_CHECK(iccoa_ble_hci_get_bd_addr(ctx, NULL, bd_str) &&
                   strcmp(bd_str, "66:55:44:33:22:11") == 0,
                   "Part A: real MAC from ready=1 ack not applied");

        TEST_CHECK(iccoa_ble_hci_shutdown(ctx) == ICCOA_OK, "Part A: shutdown failed");
        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
        (void)remove(port_file);
        /* Drain any trailing datagrams on hub_sock before Part B */
        while (test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), NULL, 10u) > 0) {}
    }

    /* ------------------------------------------------------------------
     * Part B: ICCOA boots first and acquires direct USB 0BDA:8771; 5s later
     *         HiCar starts contended (publishes Hub file WITHOUT bt_mac and
     *         replies ack ready:0, bt_mac:"") -> ICCOA immediately calls
     *         release() to unblock HiCar, switches to Hub mode, and applies
     *         subsequent pushed ack (ready:1 + real MAC) + client_info!
     * ------------------------------------------------------------------ */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, ICCOA_RTL_LMP_SUBVER_8761_ROM, 1u);
        m.ready    = false;
        m.attached = false;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.hub_port_file, sizeof(cfg.hub_port_file), "%s", port_file);
        cfg.hub_ttl_sec          = 8u;
        cfg.hub_sync_interval_ms = 500u;
        cfg.hub_reply_port       = 0u;
        cfg.fw_override_path[0]  = '\0';
        cfg.cfg_override_path[0] = '\0';

        cb_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info = rec_on_client;
        cbs.user           = &rec;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_lifecycle_transport(&m), &cfg, &cbs);
        TEST_CHECK(ctx != NULL, "Part B: create failed");
        TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "Part B: worker start failed");

        /* Step 1: ICCOA acquires direct USB first (no Hub file yet) */
        iccoa_ble_hci_stats_t st;
        for (int i = 0; i < 60; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB && st.adv_enabled) break;
            iccoa_sleep_ms(25u);
        }
        TEST_CHECK(st.initialized && st.active_mode == ICCOA_BLE_MODE_DIRECT_USB && st.adv_enabled,
                   "Part B Step 1: ICCOA did not acquire direct USB first");
        char initial_bd[18];
        TEST_CHECK(iccoa_ble_hci_get_bd_addr(ctx, NULL, initial_bd),
                   "Part B Step 1: direct USB BD_ADDR not populated");

        /* Step 2: HiCar starts contended -> writes Hub file with NO bt_mac= line */
        uint64_t now_sec = iccoa_time_ms() / 1000ULL;
        TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 5050, now_sec, NULL),
                   "Part B Step 2: failed to write contested hub file");

        char pkt[2048];
        uint16_t src_port = 0u;
        int rlen = test_udp_recv_wait(hub_sock, pkt, sizeof(pkt), &src_port, 1500u);
        TEST_CHECK(rlen > 0 && src_port != 0u && strstr(pkt, "\"cmd\":\"iccoa_sync\"") != NULL,
                   "Part B Step 2: ICCOA did not yield to contested Hub");

        mock_lock(&m.mu);
        uint32_t rel_b = m.release_calls;
        bool     att_b = m.attached;
        bool     adv_b = m.adv_enabled;
        mock_unlock(&m.mu);
        TEST_CHECK(rel_b == 1u && !att_b && !adv_b,
                   "Part B Step 2: direct USB MUST be released immediately to unblock HiCar");

        /* Step 3: Contested Hub replies ack(ready:0, bt_mac:"") & all-zero guard check */
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                          "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"\",\"ready\":0}"),
                   "Part B Step 3: failed to send empty-MAC ready=0 ack");
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                          "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"00:00:00:00:00:00\",\"ready\":0}"),
                   "Part B Step 3: failed to send zero-MAC ready=0 ack");
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.hub_acks_rx >= 2u) break;
            iccoa_sleep_ms(20u);
        }
        char mid_bd[18];
        TEST_CHECK(st.active_mode == ICCOA_BLE_MODE_BT_HUB && st.hub_mode_active &&
                   st.hub_acks_rx >= 2u && !st.hub_ready && !st.adv_enabled,
                   "Part B Step 3: contested ready=0 ack state mismatch");
        TEST_CHECK(iccoa_ble_hci_get_bd_addr(ctx, NULL, mid_bd) && strcmp(mid_bd, initial_bd) == 0,
                   "Part B Step 3: empty/all-zero bt_mac MUST NOT overwrite existing bd_addr_lsb");

        /* Step 4: HiCar attaches 0BDA:8771 -> updates Hub file & proactively pushes ready=1 + real MAC */
        TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 5050, now_sec, "98:76:54:32:10:AB"),
                   "Part B Step 4: failed to update hub file with real bt_mac");
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port,
                                          "{\"evt\":\"ack\",\"ok\":1,\"bt_mac\":\"98:76:54:32:10:AB\",\"ready\":1}"),
                   "Part B Step 4: failed to push ready=1 real-MAC ack");
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.hub_ready && st.adv_enabled) break;
            iccoa_sleep_ms(20u);
        }
        char final_bd[18];
        TEST_CHECK(st.hub_ready && st.adv_enabled &&
                   iccoa_ble_hci_get_bd_addr(ctx, NULL, final_bd) &&
                   strcmp(final_bd, "98:76:54:32:10:ab") == 0,
                   "Part B Step 4: pushed ready=1 real MAC did not complete Hub takeover");

        /* Step 5: Hub forwards client_info seamlessly after contested handover */
        const char *ci_msg =
            "{\"evt\":\"client_info\",\"pin\":\"334455\",\"peer_bt_mac\":\"aa:bb:cc:11:22:33\","
            "\"client_json\":\"{\\\"id\\\":\\\"s26u_takeover\\\",\\\"model\\\":\\\"SM-S9480\\\","
            "\\\"band\\\":1,\\\"type\\\":1002}\"}";
        TEST_CHECK(test_udp_send_loopback(hub_sock, src_port, ci_msg),
                   "Part B Step 5: failed to send client_info");
        for (int i = 0; i < 40; i++) {
            if (rec.client_calls >= 1) break;
            iccoa_sleep_ms(20u);
        }
        TEST_CHECK(rec.client_calls == 1 && strcmp(rec.last_client.pin_or_auth, "334455") == 0,
                   "Part B Step 5: client_info callback failed after contested handover");

        TEST_CHECK(iccoa_ble_hci_shutdown(ctx) == ICCOA_OK, "Part B: shutdown failed");
        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
    }

    test_udp_close(&hub_sock);
    (void)remove(port_file);
}

static void test_v203_wireless_pin_gate_and_hub_sync_pin(void) {
    /* 1. Pure verifier unit checks */
    TEST_CHECK(iccoa_ble_verify_client_pin("123456", NULL), "default 123456 must pass");
    TEST_CHECK(iccoa_ble_verify_client_pin(" 123456 \r\n", "123456"), "trimmed 123456 must pass");
    TEST_CHECK(!iccoa_ble_verify_client_pin("000000", "123456"), "wrong 6-digit PIN must fail");
    TEST_CHECK(!iccoa_ble_verify_client_pin("12345", "123456"), "5-digit PIN must fail");
    TEST_CHECK(!iccoa_ble_verify_client_pin("1234567", "123456"), "7-digit PIN must fail");
    TEST_CHECK(!iccoa_ble_verify_client_pin("", "123456"), "empty PIN must fail");
    TEST_CHECK(!iccoa_ble_verify_client_pin(NULL, "123456"), "NULL PIN must fail");
    TEST_CHECK(iccoa_ble_verify_client_pin("{\"authCode\":\"abc123\"}", "654321"), "paired {...} JSON must pass");
    TEST_CHECK(!iccoa_ble_verify_client_pin("{broken", "654321"), "unclosed brace must fail");
    TEST_CHECK(iccoa_ble_verify_client_pin("654321", "654321"), "custom 6-digit PIN must pass");
    TEST_CHECK(!iccoa_ble_verify_client_pin("123456", "654321"), "default PIN must fail when custom PIN set");

    /* 2. Direct USB GATT ...9101 strict PIN gate (zero PSK disclosure on mismatch!) */
    const char *tmp_log    = "build/host/test_ble_pin_reject.log";
    const char *secret_psk = "StrictPinSecretWPA2Key88";
    (void)remove(tmp_log);
    iccoa_log_init(tmp_log, ICCOA_LOG_WARN, false);

    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_8777");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "%s", secret_psk);
    TEST_CHECK(strcmp(cfg.wifi.wifi_pin, "123456") == 0, "default wifi_pin must be 123456");

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_client_info = rec_on_client;
    cbs.on_notify_sent = rec_on_notify;
    cbs.user           = &rec;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
    TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "init failed");

    const uint16_t h1 = 0x0090u;
    mock_inject_le_connect(&m, h1);
    drain_engine(ctx);

    uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
    mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);

    /* 2a. Unauthorized ATT Read of ...9102 before valid ...9101 Write MUST return empty (0B PSK leak!) */
    uint32_t tx_before_rd = m.att_tx_count;
    uint8_t rd_tx[3] = { ICCOA_ATT_OP_READ_REQ, (uint8_t)(ICCOA_BLE_HDL_UNION_TX_VAL & 0xFFu), 0x00 };
    mock_inject_peer_att(&m, h1, rd_tx, sizeof(rd_tx), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx_before_rd + 1u &&
               m.att_tx_pdus[tx_before_rd].data[0] == ICCOA_ATT_OP_READ_RSP &&
               m.att_tx_pdus[tx_before_rd].len == 1u,
               "Unverified ATT Read on ...9102 must return 0 bytes (zero PSK disclosure)");

    /* 2b. Wrong 6-digit PIN "000000" -> WriteRsp ONLY, ZERO ...9102 Notify, ZERO on_client_info! */
    const char *bad_pin_json =
        "{\"id\":\"intruder1\",\"model\":\"StrangerPhone\",\"name\":\"Bad\",\"pinCodeOrAuthentication\":\"000000\",\"band\":1,\"type\":1002}";
    uint8_t wp[512];
    wp[0] = ICCOA_ATT_OP_WRITE_REQ;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, bad_pin_json, strlen(bad_pin_json));
    uint32_t tx_before_bad = m.att_tx_count;
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(bad_pin_json), 27u);
    drain_engine(ctx);

    TEST_CHECK(m.att_tx_count == tx_before_bad + 1u &&
               m.att_tx_pdus[tx_before_bad].data[0] == ICCOA_ATT_OP_WRITE_RSP,
               "Wrong PIN must NOT emit ...9102 Notify!");
    TEST_CHECK(rec.client_calls == 0 && rec.notify_calls == 0,
               "Wrong PIN must NOT trigger on_client_info or on_notify_sent!");
    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.pin_rejects == 1u && st.server_notifies_tx == 0u, "pin_rejects must be 1");

    /* 2c. Empty pinCodeOrAuthentication -> also rejected with zero PSK disclosure! */
    const char *empty_pin_json =
        "{\"id\":\"intruder2\",\"model\":\"EmptyPin\",\"pinCodeOrAuthentication\":\"\",\"band\":1,\"type\":1002}";
    wp[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, empty_pin_json, strlen(empty_pin_json));
    uint32_t tx_before_emp = m.att_tx_count;
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(empty_pin_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx_before_emp && rec.client_calls == 0 && rec.notify_calls == 0,
               "Empty PIN must be rejected with zero ATT TX");
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.pin_rejects == 2u && st.server_notifies_tx == 0u, "pin_rejects must be 2");

    /* 2d. Correct default PIN "123456" -> emits ...9102 Notify + triggers on_client_info! */
    const char *good_pin_json =
        "{\"id\":\"s26_ok\",\"model\":\"SM-S9480\",\"name\":\"S26U\",\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
    wp[0] = ICCOA_ATT_OP_WRITE_REQ;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, good_pin_json, strlen(good_pin_json));
    uint32_t tx_before_good = m.att_tx_count;
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(good_pin_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx_before_good + 2u &&
               m.att_tx_pdus[tx_before_good].data[0] == ICCOA_ATT_OP_WRITE_RSP &&
               m.att_tx_pdus[tx_before_good + 1u].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF,
               "Matching 123456 PIN must emit WriteRsp + ...9102 Notify");
    TEST_CHECK(rec.client_calls == 1 && rec.notify_calls == 1 &&
               strstr(rec.last_server_json, secret_psk) != NULL,
               "Matching 123456 must deliver creds and invoke on_client_info");

    /* 2e. Hot-update custom PIN to "654321" -> "123456" now rejected, paired {...} JSON still passes! */
    mock_inject_disconnect(&m, h1, 0x13u);
    drain_engine(ctx);
    iccoa_ble_wifi_creds_t w_new = cfg.wifi;
    snprintf(w_new.wifi_pin, sizeof(w_new.wifi_pin), "654321");
    TEST_CHECK(iccoa_ble_hci_update_wifi_creds(ctx, &w_new) == ICCOA_OK, "update custom PIN failed");

    const uint16_t h2 = 0x0091u;
    mock_inject_le_connect(&m, h2);
    drain_engine(ctx);
    mock_inject_peer_att(&m, h2, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);

    /* Old "123456" now rejected */
    wp[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, good_pin_json, strlen(good_pin_json));
    uint32_t tx_before_old = m.att_tx_count;
    mock_inject_peer_att(&m, h2, wp, 3u + strlen(good_pin_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx_before_old && rec.client_calls == 1 && rec.notify_calls == 1,
               "Old default 123456 must be rejected after changing wifi_pin to 654321");

    /* Paired device {...} fast-reconnect JSON MUST pass without re-entering PIN */
    const char *paired_json =
        "{\"id\":\"s26_paired\",\"model\":\"SM-S9480\",\"pinCodeOrAuthentication\":\"{\\\"authCode\\\":\\\"fast_reconnect_tok\\\"}\",\"band\":1,\"type\":1002}";
    wp[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, paired_json, strlen(paired_json));
    uint32_t tx_before_pair = m.att_tx_count;
    mock_inject_peer_att(&m, h2, wp, 3u + strlen(paired_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx_before_pair + 1u &&
               m.att_tx_pdus[tx_before_pair].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF &&
               rec.client_calls == 2 && rec.notify_calls == 2,
               "Paired {...} JSON must pass and emit ...9102 Notify");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);

    /* Verify WARN log on PIN rejection NEVER leaked plaintext Wi-Fi PSK */
    iccoa_log_close();
    FILE *lfp = fopen(tmp_log, "rb");
    TEST_CHECK(lfp != NULL, "pin reject log not created");
    char lbuf[16384];
    size_t lgot = fread(lbuf, 1, sizeof(lbuf) - 1u, lfp);
    fclose(lfp);
    lbuf[lgot] = '\0';
    (void)remove(tmp_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
    TEST_CHECK(strstr(lbuf, "ICCOA BLE PIN mismatch") != NULL, "PIN mismatch WARN missing in log");
    TEST_CHECK(strstr(lbuf, secret_psk) == NULL, "PIN mismatch log MUST NOT leak plaintext PSK!");
}

/* Hook for v2.0.4/v2.0.5 flow-control test: when conservative 2-pkt window fills,
 * release 2 credits via 0x13; on first hit also inject deferred 0x10 + 0x1A + multi-handle 0x13! */
static void hook_release_2_on_window_full(mock_rtl_ctrl_t *m, uint16_t conn_hdl) {
    if (m->ctrl_inflight == ICCOA_BLE_LE_ACL_TX_WINDOW) {
        if (m->hook_calls == 0u) {
            /* Push an unrelated event FIRST to prove deferred_evts queues it without dropping or recursing */
            mock_inject_hw_error(m, 0x42u);
            /* Push 0x1A Data_Buffer_Overflow to prove immediate LOGE + counter */
            mock_inject_data_buf_overflow(m, 0x01u);
            /* Multi-handle non-interleaved 0x13: handle[0]=0x0099(other), handle[1]=conn_hdl|0x2000 -> cnt=2 */
            uint16_t hdls[2] = { 0x0099u, (uint16_t)(conn_hdl | 0x2000u) };
            uint16_t cnts[2] = { 9u, 2u };
            mock_inject_ncp_multi(m, 2u, hdls, cnts);
        } else {
            uint16_t h = conn_hdl;
            uint16_t c = 2u;
            mock_inject_ncp_multi(m, 1u, &h, &c);
        }
        m->hook_calls++;
        m->ctrl_inflight = 0u;
    }
}

/* Hook for v2.0.4 Test 1d: when 2nd ACL fragment fills le_pkts=2, inject 0x05 disconnect! */
static void hook_disconnect_on_full(mock_rtl_ctrl_t *m, uint16_t conn_hdl) {
    if (m->ctrl_inflight == 2u) {
        mock_inject_disconnect(m, conn_hdl, 0x13u);
    }
}

static void test_v204_le_acl_flow_control_ncp_deferred_and_errors(void) {
    /* 1. Pure Bluetooth Core Spec Vol 2 Part E §7.7.19 non-interleaved 0x13 parser tests */
    {
        /* N=3: [0x13, plen=13, N=3, h0=0x0018, h1=0x2019, h2=0xF020, c0=4, c1=1, c2=7] */
        uint8_t evt3[15] = {
            0x13, 13, 3,
            0x18, 0x00,  0x19, 0x20,  0x20, 0xF0,
            0x04, 0x00,  0x01, 0x00,  0x07, 0x00
        };
        iccoa_hci_ncp_entry_t out[4];
        memset(out, 0, sizeof(out));
        int n = iccoa_hci_parse_num_comp_pkts(evt3, sizeof(evt3), out, 4u);
        TEST_CHECK(n == 3, "N=3 non-interleaved parse must return 3");
        TEST_CHECK(out[0].handle == 0x0018u && out[0].completed == 4u, "entry[0] mismatch");
        TEST_CHECK(out[1].handle == 0x0019u && out[1].completed == 1u, "entry[1] mask/count mismatch");
        TEST_CHECK(out[2].handle == 0x0020u && out[2].completed == 7u, "entry[2] mask/count mismatch");

        /* Truncated plen < 1 + 4*N must fail */
        uint8_t trunc_evt[14];
        memcpy(trunc_evt, evt3, sizeof(trunc_evt));
        trunc_evt[1] = 12u; /* < 1 + 12 = 13 */
        TEST_CHECK(iccoa_hci_parse_num_comp_pkts(trunc_evt, sizeof(trunc_evt), out, 4u) == ICCOA_ERR_PROTO,
                   "truncated plen < 1+4*N must return PROTO");
        /* evt_len shorter than 2 + plen must fail */
        TEST_CHECK(iccoa_hci_parse_num_comp_pkts(evt3, sizeof(evt3) - 1u, out, 4u) == ICCOA_ERR_PROTO,
                   "truncated evt_len must return PROTO");
        /* Wrong event opcode must fail */
        uint8_t bad_op[7] = { 0x14, 5, 1, 0x18, 0x00, 0x01, 0x00 };
        TEST_CHECK(iccoa_hci_parse_num_comp_pkts(bad_op, sizeof(bad_op), out, 4u) == ICCOA_ERR_PROTO,
                   "non-0x13 event must return PROTO");
        /* N=0 empty NCP is valid per spec */
        uint8_t zero_evt[3] = { 0x13, 1, 0 };
        TEST_CHECK(iccoa_hci_parse_num_comp_pkts(zero_evt, sizeof(zero_evt), out, 4u) == 0,
                   "N=0 NCP must return 0");
    }

    /* 2. LE_Read_Buffer_Size (0x2002) fallback to Read_Buffer_Size (0x1005) & conservative 4 */
    const char *tmp_log = "build/host/test_ble_v204_flow.log";
    const char *secret_psk = "FlowKey998"; /* 154B JSON + 3B ATT + 4B L2CAP = 161B = 6x27B Notify + 1 WriteRsp = exact 7 pkts! */
    (void)remove(tmp_log);
    iccoa_log_init(tmp_log, ICCOA_LOG_INFO, false);
    {
        /* 2a. le_mtu=0, le_pkts=0 -> fallback to br_mtu=1021, br_pkts=6; unsupported 0x2024 ignored */
        mock_rtl_ctrl_t mf;
        mock_init(&mf, 0x64CDu, 1u);
        mf.le_acl_mtu      = 0u;
        mf.le_acl_max_pkts = 0u;
        mf.br_acl_mtu      = 1021u;
        mf.br_acl_max_pkts = 6u;
        mf.fail_dle_cmd    = true;

        iccoa_ble_hci_config_t fcfg;
        iccoa_ble_hci_config_init_defaults(&fcfg);
        iccoa_ble_hci_t *fctx = iccoa_ble_hci_create(mock_as_transport(&mf), &fcfg, NULL);
        TEST_CHECK(fctx != NULL && iccoa_ble_hci_init(fctx) == ICCOA_OK, "BR fallback init failed");
        iccoa_ble_hci_stats_t fst;
        iccoa_ble_hci_get_stats(fctx, &fst);
        TEST_CHECK(fst.controller_acl_mtu == 1021u && fst.le_acl_max_pkts == 6u &&
                   fst.br_acl_mtu == 1021u && fst.br_acl_max_pkts == 6u &&
                   mf.dle_cmd_count == 1u && mf.read_buf_size_count == 1u,
                   "LE=0 fallback to BR buffer size mismatch");
        iccoa_ble_hci_destroy(fctx);
        mock_destroy(&mf);

        /* 2b. le=0 AND br=0 -> conservative fallback (27B, 4 pkts) */
        mock_rtl_ctrl_t mc;
        mock_init(&mc, 0x64CDu, 1u);
        mc.le_acl_mtu      = 0u;
        mc.le_acl_max_pkts = 0u;
        mc.br_acl_mtu      = 0u;
        mc.br_acl_max_pkts = 0u;
        iccoa_ble_hci_t *cctx = iccoa_ble_hci_create(mock_as_transport(&mc), &fcfg, NULL);
        TEST_CHECK(cctx != NULL && iccoa_ble_hci_init(cctx) == ICCOA_OK, "conservative fallback init failed");
        iccoa_ble_hci_get_stats(cctx, &fst);
        TEST_CHECK(fst.controller_acl_mtu == 27u && fst.le_acl_max_pkts == 4u,
                   "conservative fallback must yield le_mtu=27, le_pkts=4");
        iccoa_ble_hci_destroy(cctx);
        mock_destroy(&mc);
    }

    /* 3. Real-car scenario: le_mtu=27, le_pkts=4 -> 7-packet burst (WriteRsp + 159B Notify)
     *    pumps 0x13 credit return, logs 0x1A, and defers non-0x13 event with ZERO drop / ZERO recursion! */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);
        m.le_acl_mtu      = 27u;
        m.le_acl_max_pkts = 4u;
        m.br_acl_mtu      = 1021u;
        m.br_acl_max_pkts = 6u;
        m.manual_ncp      = true;
        m.on_acl_tx_hook  = hook_release_2_on_window_full;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.wifi.car_name, sizeof(cfg.wifi.car_name), "VW Touareg");
        snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_8777");
        snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "%s", secret_psk);
        snprintf(cfg.wifi.bssid, sizeof(cfg.wifi.bssid), "aa:bb:cc:dd:ee:ff");
        snprintf(cfg.wifi.ip, sizeof(cfg.wifi.ip), "10.174.189.1");
        cfg.wifi.port      = 57209u;
        cfg.wifi.freq_mhz  = 2437u;
        cfg.wifi.wifi_type = 1002;

        cb_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info      = rec_on_client;
        cbs.on_notify_sent      = rec_on_notify;
        cbs.on_ble_connected    = rec_on_conn;
        cbs.on_ble_disconnected = rec_on_disc;
        cbs.user                = &rec;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
        TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "flow init failed");

        const uint16_t h1 = 0x0018u;
        mock_inject_le_connect(&m, h1);
        drain_engine(ctx);

        /* Negotiate MTU=512 (sends 1 ACL pkt -> release it via 0x13 so burst starts clean at 0/4) */
        uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
        mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
        drain_engine(ctx);
        uint16_t h_one = h1, c_one = 1u;
        mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
        m.ctrl_inflight = 0u;
        drain_engine(ctx);

        uint32_t acl_before = m.acl_tx_count;
        uint32_t att_before = m.att_tx_count;
        const char *s26_write =
            "{\"id\":\"aabbccddeeff\",\"model\":\"SM-S9480\",\"name\":\"Galaxy S26 Ultra\","
            "\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"mac\":\"02:00:00:00:00:00\",\"type\":1002}";
        uint8_t wp[512];
        wp[0] = ICCOA_ATT_OP_WRITE_REQ; /* 0x12 -> WriteRsp (1 pkt) + ~159B Notify (6 pkts) = 7 pkts! */
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, s26_write, strlen(s26_write));
        mock_inject_peer_att(&m, h1, wp, 3u + strlen(s26_write), 27u);
        drain_engine(ctx);

        uint32_t burst_acl = m.acl_tx_count - acl_before;
        TEST_CHECK(burst_acl == 7u, "Expected exact 7 ACL fragments (1 WriteRsp + 6 Notify frags at le_mtu=27)");
        TEST_CHECK(m.max_observed_inflight <= ICCOA_BLE_LE_ACL_TX_WINDOW,
                   "Conservative 2-pkt LE ACL TX window MUST NEVER be exceeded!");
        TEST_CHECK(m.att_tx_count == att_before + 2u, "Peer must reassemble complete WriteRsp + Notify PDU");
        TEST_CHECK(m.att_tx_pdus[att_before].data[0] == ICCOA_ATT_OP_WRITE_RSP, "ATT_WRITE_RSP missing");
        TEST_CHECK(m.att_tx_pdus[att_before + 1u].data[0] == ICCOA_ATT_OP_HANDLE_VAL_NTF &&
                   iccoa_rd_le16(m.att_tx_pdus[att_before + 1u].data + 1u) == ICCOA_BLE_HDL_UNION_TX_VAL,
                   "...9102 Notify PDU missing or truncated");

        char ntf_json[512];
        size_t ntf_len = m.att_tx_pdus[att_before + 1u].len - 3u;
        memcpy(ntf_json, m.att_tx_pdus[att_before + 1u].data + 3u, ntf_len);
        ntf_json[ntf_len] = '\0';
        TEST_CHECK(strstr(ntf_json, "\"ssid\":\"VW_WLAN_8777\"") != NULL &&
                   strstr(ntf_json, secret_psk) != NULL &&
                   strstr(ntf_json, "\"port\":\"57209\"") != NULL &&
                   strstr(ntf_json, "\"type\":1002") != NULL,
                   "Reassembled ...9102 JSON corrupted across flow-controlled 7-pkt burst");

        iccoa_ble_hci_stats_t st;
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.acl_flow_waits >= 3u, "Must have entered 2-pkt flow-control wait across 7-pkt burst");
        TEST_CHECK(st.acl_ncp_evts_rx >= 4u && st.acl_ncp_pkts_comp >= 7u, "0x13 NCP accounting mismatch");
        TEST_CHECK(st.data_buf_overflows == 1u, "0x1A Data_Buffer_Overflow counter mismatch");
        TEST_CHECK(st.server_notifies_tx == 1u && st.server_notifies_fail == 0u && rec.notify_calls == 1,
                   "Notify success telemetry mismatch");
        TEST_CHECK(st.le_acl_inflight == 1u, "Remaining le_acl_inflight accounting mismatch (7 pkts - 3x2 returned = 1)");

        /* Disconnect resets le_acl_inflight to 0 */
        mock_inject_disconnect(&m, h1, 0x13u);
        drain_engine(ctx);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.le_acl_inflight == 0u && !st.connected && m.adv_enabled,
                   "Disconnect must reset le_acl_inflight=0 and auto-resume ADV");

        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
    }

    /* 4. Flow-control wait interrupted by 0x05 Disconnection_Complete -> immediate abort,
     *    NO false 'Notify sent', 0x05 deferred & drained cleanly by main loop! */
    {
        mock_rtl_ctrl_t md;
        mock_init(&md, 0x64CDu, 1u);
        md.le_acl_mtu      = 27u;
        md.le_acl_max_pkts = 2u;
        md.manual_ncp      = true;
        md.on_acl_tx_hook  = hook_disconnect_on_full;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "%s", secret_psk);

        cb_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info      = rec_on_client;
        cbs.on_notify_sent      = rec_on_notify;
        cbs.on_ble_disconnected = rec_on_disc;
        cbs.user                = &rec;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&md), &cfg, &cbs);
        TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "disc-abort init failed");

        const uint16_t h2 = 0x0028u;
        mock_inject_le_connect(&md, h2);
        drain_engine(ctx);

        const char *s26_write =
            "{\"id\":\"disc01\",\"model\":\"SM-S9480\",\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
        uint8_t wp[256];
        wp[0] = ICCOA_ATT_OP_WRITE_REQ;
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, s26_write, strlen(s26_write));
        mock_inject_peer_att(&md, h2, wp, 3u + strlen(s26_write), 27u);
        drain_engine(ctx);

        iccoa_ble_hci_stats_t st;
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.server_notifies_tx == 0u && st.server_notifies_fail == 1u && rec.notify_calls == 0,
                   "Aborted Notify MUST NOT count as sent or fire on_notify_sent!");
        TEST_CHECK(rec.disc_calls == 1 && rec.last_disc_reason == 0x13u,
                   "Deferred 0x05 disconnect MUST be drained by poll loop and fire on_ble_disconnected!");
        TEST_CHECK(!st.connected && st.le_acl_inflight == 0u && md.adv_enabled,
                   "Post-abort disconnect must clear le_acl_inflight and resume ADV");

        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&md);
    }

    /* 5. Audit captured INFO/ERROR log: buffer sizes, Notify frags/att_op, 0x1A, deferred 0x10, 0 PSK leak */
    iccoa_log_close();
    FILE *lfp = fopen(tmp_log, "rb");
    TEST_CHECK(lfp != NULL, "flow log file not created");
    char lbuf[32768];
    size_t lgot = fread(lbuf, 1, sizeof(lbuf) - 1u, lfp);
    fclose(lfp);
    lbuf[lgot] = '\0';
    (void)remove(tmp_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);

    TEST_CHECK(strstr(lbuf, "le_mtu=1021 le_pkts=6 le_win=2 br_mtu=1021 br_pkts=6") != NULL, "BR fallback log missing");
    TEST_CHECK(strstr(lbuf, "le_mtu=27 le_pkts=4 le_win=2 br_mtu=0 br_pkts=0") != NULL, "Conservative fallback log missing");
    TEST_CHECK(strstr(lbuf, "le_mtu=27 le_pkts=4 le_win=2 br_mtu=1021 br_pkts=6") != NULL, "Real-car buffer log missing");
    TEST_CHECK(strstr(lbuf, "HCI Data_Buffer_Overflow (0x1A)") != NULL, "0x1A LOGE missing");
    TEST_CHECK(strstr(lbuf, "Notify sent (json_len=") != NULL &&
               strstr(lbuf, "frags=") != NULL &&
               strstr(lbuf, "att_op=0x12") != NULL, "Notify sent frags/att_op log missing");
    TEST_CHECK(strstr(lbuf, "HCI Hardware Error event: code=0x42") != NULL,
               "Deferred non-0x13 event (0x10 code=0x42) was dropped!");
    /* Verify deferred 0x10 was processed AFTER Notify sent (zero re-entrant recursion!) */
    TEST_CHECK(strstr(lbuf, "Notify sent (json_len=") < strstr(lbuf, "code=0x42"),
               "Deferred event must be drained AFTER Notify returns (zero recursion)");
    TEST_CHECK(strstr(lbuf, "Notify FAILED") != NULL, "Aborted Notify FAILED log missing");
    TEST_CHECK(strstr(lbuf, secret_psk) == NULL, "Flow-control log MUST NOT leak plaintext PSK!");
}

/* Hook for v2.0.4 P1-1 regression: synchronously consume the just-enqueued 0x13 NCP event
 * BEFORE send_acl() returns to ble_send_l2cap_pdu_ex(). Proves atomic pre-send reservation
 * eliminates credit underflow/leak races even with a single-slot (le_pkts=1) controller! */
static void hook_consume_ncp_inside_send_acl(mock_rtl_ctrl_t *m, uint16_t conn_hdl, void *user) {
    (void)conn_hdl;
    iccoa_ble_hci_t *ctx = (iccoa_ble_hci_t *)user;
    mock_lock(&m->mu);
    m->hook_calls++;
    mock_unlock(&m->mu);
    if (ctx) {
        (void)iccoa_ble_hci_poll_once(ctx, 0u);
    }
}

typedef struct p1_s26_cb_ctx {
    mock_mutex_t     mu;
    iccoa_ble_hci_t *ctx;
    cb_rec_t         rec;
    int              pause_rc;
} p1_s26_cb_ctx_t;

static void p1_on_client_pause_adv(void *user, const iccoa_ble_client_info_t *client,
                                   const char *raw_json, size_t raw_len) {
    (void)raw_json; (void)raw_len;
    p1_s26_cb_ctx_t *p = (p1_s26_cb_ctx_t *)user;
    /* Replicates main.c:269+1355: immediately pause ADV upon receiving ...9101 Client Info */
    int rc = iccoa_ble_hci_set_adv_paused(p->ctx, true);
    mock_lock(&p->mu);
    p->rec.client_calls++;
    p->rec.last_client = *client;
    p->pause_rc = rc;
    mock_unlock(&p->mu);
}

static void p1_on_notify_rec(void *user, const iccoa_ble_client_info_t *client,
                             const char *server_json, size_t json_len) {
    p1_s26_cb_ctx_t *p = (p1_s26_cb_ctx_t *)user;
    mock_lock(&p->mu);
    rec_on_notify(&p->rec, client, server_json, json_len);
    mock_unlock(&p->mu);
}

static void test_v204_p1_connected_pause_and_inflight_prereserve_rollback(void) {
    /* Part A [P1-2]: Connected iccoa_ble_hci_set_adv_paused(true) MUST skip HCI 0x200A
     *                AND subsequent 0x05 Disconnection_Complete MUST obey adv_paused (no ADV resume). */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, NULL);
        TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "Part A init failed");
        TEST_CHECK(m.adv_enabled, "Part A: adv must start enabled");

        const uint16_t h1 = 0x0031u;
        mock_inject_le_connect(&m, h1);
        drain_engine(ctx);

        iccoa_ble_hci_stats_t st;
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.connected && st.conn_handle == h1 && !st.adv_enabled && !m.adv_enabled,
                   "Part A: LE connect state mismatch");

        uint32_t dis_before  = m.adv_disable_calls;
        uint32_t en_before   = m.adv_enable_calls;
        uint64_t cmds_before = st.hci_cmds_sent;
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, true) == ICCOA_OK,
                   "Part A: set_adv_paused(true) while connected failed");
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(m.adv_disable_calls == dis_before && m.adv_enable_calls == en_before &&
                   st.hci_cmds_sent == cmds_before,
                   "Part A: set_adv_paused(true) while connected MUST NOT issue HCI 0x200A!");
        TEST_CHECK(st.adv_paused && st.connected && !st.adv_enabled && !m.adv_enabled,
                   "Part A: adv_paused flag must be latched while connected");

        /* Disconnect 0x05 while adv_paused==true -> MUST NOT auto-resume ADV! */
        mock_inject_disconnect(&m, h1, 0x13u);
        drain_engine(ctx);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(!st.connected && st.adv_paused && !st.adv_enabled &&
                   !m.adv_enabled && m.adv_enable_calls == en_before,
                   "Part A: 0x05 disconnect MUST obey adv_paused=true and keep ADV OFF");

        /* Unpause after disconnect -> resumes ADV cleanly */
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, false) == ICCOA_OK, "Part A: unpause failed");
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(!st.adv_paused && st.adv_enabled && m.adv_enabled &&
                   m.adv_enable_calls == en_before + 1u,
                   "Part A: unpause after disconnect must re-enable ADV");

        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
    }

    /* Part B [P1-1a]: 0x13 NCP consumed synchronously BEFORE send_acl() returns -> ZERO credit leak!
     *                 Using le_acl_max_pkts=1 guarantees even a single leaked credit deadlocks/fails. */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);
        m.le_acl_mtu              = 27u;
        m.le_acl_max_pkts         = 1u; /* Single-slot controller: zero tolerance for credit leak! */
        m.manual_ncp              = false;
        m.on_acl_tx_unlocked_hook = hook_consume_ncp_inside_send_acl;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.wifi.car_name, sizeof(cfg.wifi.car_name), "VW Touareg");
        snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_8777");
        snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "FlowKey998");
        snprintf(cfg.wifi.bssid, sizeof(cfg.wifi.bssid), "aa:bb:cc:dd:ee:ff");
        snprintf(cfg.wifi.ip, sizeof(cfg.wifi.ip), "10.174.189.1");
        cfg.wifi.port      = 57209u;
        cfg.wifi.freq_mhz  = 2437u;
        cfg.wifi.wifi_type = 1002;

        cb_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info = rec_on_client;
        cbs.on_notify_sent = rec_on_notify;
        cbs.user           = &rec;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
        TEST_CHECK(ctx != NULL, "Part B create failed");
        m.hook_user = ctx;
        TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "Part B init failed");

        const uint16_t h2 = 0x0035u;
        mock_inject_le_connect(&m, h2);
        drain_engine(ctx);

        /* MTU exchange (1 ACL pkt -> 0x13 consumed inside send_acl -> inflight must be 0!) */
        uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
        mock_inject_peer_att(&m, h2, mtu_req, sizeof(mtu_req), 27u);
        drain_engine(ctx);
        iccoa_ble_hci_stats_t st;
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.le_acl_inflight == 0u && st.acl_ncp_pkts_comp == 1u && m.hook_calls == 1u,
                   "Part B: MTU rsp synchronous 0x13 must leave le_acl_inflight==0");

        /* Full 7-packet burst (WriteRsp + 6 Notify frags) with le_pkts=1 and in-send_acl 0x13 return */
        const char *s26_write =
            "{\"id\":\"aabbccddeeff\",\"model\":\"SM-S9480\",\"name\":\"Galaxy S26 Ultra\","
            "\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"mac\":\"02:00:00:00:00:00\",\"type\":1002}";
        uint8_t wp[512];
        wp[0] = ICCOA_ATT_OP_WRITE_REQ;
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, s26_write, strlen(s26_write));
        mock_inject_peer_att(&m, h2, wp, 3u + strlen(s26_write), 27u);
        drain_engine(ctx);

        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.server_notifies_tx == 1u && st.server_notifies_fail == 0u && rec.notify_calls == 1,
                   "Part B: 7-pkt burst with in-send_acl 0x13 must succeed completely under le_pkts=1");
        TEST_CHECK(st.le_acl_inflight == 0u && st.acl_flow_waits == 0u &&
                   st.acl_ncp_pkts_comp == 8u && m.hook_calls == 8u,
                   "Part B: zero le_acl_inflight leak expected after 8 in-send_acl 0x13 completions");

        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
    }

    /* Part C [P1-1b]: send_acl() failure MUST roll back pre-reserved le_acl_inflight credit cleanly */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);
        m.le_acl_mtu      = 27u;
        m.le_acl_max_pkts = 2u;
        m.manual_ncp      = true;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "FlowKey998");

        cb_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info = rec_on_client;
        cbs.on_notify_sent = rec_on_notify;
        cbs.user           = &rec;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
        TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "Part C init failed");

        const uint16_t h3 = 0x0036u;
        mock_inject_le_connect(&m, h3);
        drain_engine(ctx);

        uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
        mock_inject_peer_att(&m, h3, mtu_req, sizeof(mtu_req), 27u);
        drain_engine(ctx);
        uint16_t h_one = h3, c_one = 1u;
        mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
        m.ctrl_inflight = 0u;
        drain_engine(ctx);

        const char *s26_cmd =
            "{\"id\":\"rb01\",\"model\":\"SM-S9480\",\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
        uint8_t wp[256];
        wp[0] = ICCOA_ATT_OP_WRITE_CMD; /* No WriteRsp -> Notify frag #1 is send_acl attempt #1 */
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, s26_cmd, strlen(s26_cmd));

        /* Subcase C1: fail on 1st fragment (inflight 0 -> reserve 1 -> fail -> rollback to 0) */
        m.acl_tx_attempts  = 0u;
        m.fail_acl_on_call = 1u;
        mock_inject_peer_att(&m, h3, wp, 3u + strlen(s26_cmd), 27u);
        drain_engine(ctx);
        iccoa_ble_hci_stats_t st;
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.server_notifies_fail == 1u && st.server_notifies_tx == 0u && rec.notify_calls == 0,
                   "Part C1: failed frag #1 must fail Notify cleanly");
        TEST_CHECK(st.le_acl_inflight == 0u,
                   "Part C1: failed frag #1 MUST roll back le_acl_inflight from 1 back to 0");

        /* Subcase C2: frag #1 succeeds (inflight=1), frag #2 fails (reserve 2 -> fail -> rollback to 1) */
        m.acl_tx_attempts  = 0u;
        m.fail_acl_on_call = 2u;
        mock_inject_peer_att(&m, h3, wp, 3u + strlen(s26_cmd), 27u);
        drain_engine(ctx);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.server_notifies_fail == 2u && st.server_notifies_tx == 0u && rec.notify_calls == 0,
                   "Part C2: failed frag #2 must fail Notify cleanly");
        TEST_CHECK(st.le_acl_inflight == 1u,
                   "Part C2: failed frag #2 MUST roll back to 1 (only frag #1 remains inflight)");

        /* Release frag #1 credit via 0x13 -> inflight returns to exact 0 */
        mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
        m.ctrl_inflight = 0u;
        drain_engine(ctx);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.le_acl_inflight == 0u, "Part C2: 0x13 for frag #1 must bring le_acl_inflight to 0");

        /* Subcase C3: clear fault -> full Notify succeeds cleanly with zero residual leak */
        m.fail_acl_on_call = 0u;
        m.manual_ncp       = false;
        mock_inject_peer_att(&m, h3, wp, 3u + strlen(s26_cmd), 27u);
        drain_engine(ctx);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(st.server_notifies_tx == 1u && rec.notify_calls == 1 && st.le_acl_inflight == 0u,
                   "Part C3: post-rollback Notify must succeed with le_acl_inflight==0");

        iccoa_ble_hci_destroy(ctx);
        mock_destroy(&m);
    }

    /* Part D [Combined S26U Real-Car Sequence]: Background worker + on_client_info calling
     *        set_adv_paused(true) + main thread concurrent set_adv_paused(true) during 7-pkt Notify burst */
    {
        mock_rtl_ctrl_t m;
        mock_init(&m, 0x64CDu, 1u);
        m.le_acl_mtu      = 27u;
        m.le_acl_max_pkts = 4u;
        m.manual_ncp      = false;

        iccoa_ble_hci_config_t cfg;
        iccoa_ble_hci_config_init_defaults(&cfg);
        snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "FlowKey998");

        p1_s26_cb_ctx_t cbctx;
        memset(&cbctx, 0, sizeof(cbctx));
        mock_lock_init(&cbctx.mu);
        cbctx.pause_rc = -999;

        iccoa_ble_hci_callbacks_t cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_client_info = p1_on_client_pause_adv;
        cbs.on_notify_sent = p1_on_notify_rec;
        cbs.user           = &cbctx;

        iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
        TEST_CHECK(ctx != NULL, "Part D create failed");
        cbctx.ctx = ctx;
        TEST_CHECK(iccoa_ble_hci_init(ctx) == ICCOA_OK, "Part D init failed");
        TEST_CHECK(iccoa_ble_hci_start(ctx) == ICCOA_OK, "Part D worker start failed");

        const uint16_t h4 = 0x0037u;
        mock_lock(&m.mu);
        mock_inject_le_connect(&m, h4);
        uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
        mock_inject_peer_att(&m, h4, mtu_req, sizeof(mtu_req), 27u);
        mock_unlock(&m.mu);

        iccoa_ble_hci_stats_t st;
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (st.connected && st.att_mtu == 512u && st.le_acl_inflight == 0u) break;
            iccoa_sleep_ms(5u);
        }
        TEST_CHECK(st.connected && st.att_mtu == 512u, "Part D: connect/MTU setup timed out");

        mock_lock(&m.mu);
        uint32_t dis_before = m.adv_disable_calls;
        mock_unlock(&m.mu);
        const char *s26_write =
            "{\"id\":\"s26real\",\"model\":\"SM-S9480\",\"name\":\"Galaxy S26 Ultra\","
            "\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
        uint8_t wp[512];
        wp[0] = ICCOA_ATT_OP_WRITE_REQ;
        iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
        memcpy(wp + 3u, s26_write, strlen(s26_write));

        mock_lock(&m.mu);
        mock_inject_peer_att(&m, h4, wp, 3u + strlen(s26_write), 27u);
        mock_unlock(&m.mu);

        /* Also invoke set_adv_paused(true) concurrently from main thread during burst */
        TEST_CHECK(iccoa_ble_hci_set_adv_paused(ctx, true) == ICCOA_OK,
                   "Part D: concurrent main-thread set_adv_paused(true) failed");

        int cli_c = 0, ntf_c = 0, p_rc = -999;
        for (int i = 0; i < 60; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            mock_lock(&cbctx.mu);
            cli_c = cbctx.rec.client_calls;
            ntf_c = cbctx.rec.notify_calls;
            p_rc  = cbctx.pause_rc;
            mock_unlock(&cbctx.mu);
            if (st.server_notifies_tx >= 1u && ntf_c >= 1 && st.le_acl_inflight == 0u) break;
            iccoa_sleep_ms(5u);
        }
        mock_lock(&m.mu);
        uint32_t dis_after = m.adv_disable_calls;
        mock_unlock(&m.mu);
        TEST_CHECK(p_rc == ICCOA_OK && cli_c == 1 && ntf_c == 1,
                   "Part D: S26U handshake callbacks mismatch");
        TEST_CHECK(dis_after == dis_before,
                   "Part D: ZERO 0x200A LE_Set_Adv_Enable(0) allowed while BLE peer connected!");
        TEST_CHECK(st.server_notifies_tx == 1u && st.server_notifies_fail == 0u &&
                   st.le_acl_inflight == 0u && st.adv_paused,
                   "Part D: post-burst state must show 0 credit leak and adv_paused=true");

        /* Peer disconnects -> worker MUST keep ADV OFF */
        mock_lock(&m.mu);
        uint32_t en_before = m.adv_enable_calls;
        mock_inject_disconnect(&m, h4, 0x13u);
        mock_unlock(&m.mu);
        for (int i = 0; i < 40; i++) {
            iccoa_ble_hci_get_stats(ctx, &st);
            if (!st.connected) break;
            iccoa_sleep_ms(5u);
        }
        iccoa_sleep_ms(10u);
        mock_lock(&m.mu);
        bool hw_adv = m.adv_enabled;
        uint32_t en_after = m.adv_enable_calls;
        mock_unlock(&m.mu);
        iccoa_ble_hci_get_stats(ctx, &st);
        TEST_CHECK(!st.connected && st.adv_paused && !st.adv_enabled && !hw_adv && en_after == en_before,
                   "Part D: post-handshake 0x05 disconnect MUST NOT resume ADV while paused");

        iccoa_ble_hci_stop(ctx);
        iccoa_ble_hci_destroy(ctx);
        mock_lock_destroy(&cbctx.mu);
        mock_destroy(&m);
    }
}

/* Hook for v2.0.5 paced 2-pkt window test under le_pkts=8:
 * Releases 2 credits on first two 2-pkt bursts (4 pkts returned), leaving final 2 pkts
 * inflight so test can verify async 0x13 drain -> Notify ACKed! */
static void hook_v205_paced_2pkt_leave_tail(mock_rtl_ctrl_t *m, uint16_t conn_hdl) {
    if (m->ctrl_inflight == ICCOA_BLE_LE_ACL_TX_WINDOW && m->hook_calls < 2u) {
        uint16_t h = conn_hdl;
        uint16_t c = 2u;
        mock_inject_ncp_multi(m, 1u, &h, &c);
        m->hook_calls++;
        m->ctrl_inflight = 0u;
    }
}

static void test_v205_le_evt_mask_2pkt_window_dle_conn_update_and_ack(void) {
    TEST_CHECK(ICCOA_BLE_LE_ACL_TX_WINDOW == 2u, "ICCOA_BLE_LE_ACL_TX_WINDOW must be 2");

    const char *tmp_log    = "build/host/test_ble_v205_hardening.log";
    const char *secret_psk = "FlowKey998"; /* Produces 6x27B LE ACL fragments for ...9102 Notify */
    (void)remove(tmp_log);
    iccoa_log_init(tmp_log, ICCOA_LOG_INFO, false);

    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);
    m.le_acl_mtu      = 27u;
    m.le_acl_max_pkts = 8u; /* Matches real RTL8761B (0BDA:8771) */
    m.br_acl_mtu      = 1021u;
    m.br_acl_max_pkts = 6u;
    m.manual_ncp      = true;

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    snprintf(cfg.wifi.car_name, sizeof(cfg.wifi.car_name), "VW Touareg");
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_8777");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "%s", secret_psk);
    snprintf(cfg.wifi.bssid, sizeof(cfg.wifi.bssid), "aa:bb:cc:dd:ee:ff");
    snprintf(cfg.wifi.ip, sizeof(cfg.wifi.ip), "10.174.189.1");
    cfg.wifi.port      = 57209u;
    cfg.wifi.freq_mhz  = 2437u;
    cfg.wifi.wifi_type = 1002;

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_client_info = rec_on_client;
    cbs.on_notify_sent = rec_on_notify;
    cbs.user           = &rec;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
    TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "v2.0.5 init failed");

    /* 1. Verify LE_Set_Event_Mask (0x2001): byte[0] == 0x5F (bit 5 masked, bit 6 DLE & bit 2 ConnUpdate kept) */
    TEST_CHECK(m.le_evt_mask_seen, "LE_Set_Event_Mask (0x2001) was not sent during init");
    TEST_CHECK(m.last_le_evt_mask[0] == 0x5Fu, "k_le_evt_mask[0] MUST be 0x5F (bit 5 0x20 masked out)");
    TEST_CHECK((m.last_le_evt_mask[0] & 0x20u) == 0u, "bit 5 LE_Remote_Connection_Parameter_Request must be OFF");
    TEST_CHECK((m.last_le_evt_mask[0] & 0x40u) != 0u, "bit 6 LE_Data_Length_Change must remain ON");
    TEST_CHECK((m.last_le_evt_mask[0] & 0x04u) != 0u, "bit 2 LE_Connection_Update_Complete must remain ON");
    TEST_CHECK(m.last_le_evt_mask[1] == 0x02u, "k_le_evt_mask[1] must preserve Enhanced Conn Complete (0x02)");

    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.le_acl_max_pkts == 8u && st.le_acl_tx_window == 2u,
               "Effective LE ACL TX window under le_pkts=8 must be clamped to 2");

    /* 2. Connect & verify 0x3E/0x07 (DLE) + 0x3E/0x03 (ConnUpdate) valid + truncated event parsing */
    const uint16_t h1 = 0x0018u;
    mock_inject_le_connect(&m, h1);
    drain_engine(ctx);

    /* Valid 0x3E/0x07 (plen=11) & 0x3E/0x03 (plen=10) */
    mock_inject_le_dle_change(&m, h1, 251u, 2120u, 251u, 2120u);
    mock_inject_le_conn_update(&m, 0x00u, h1, 24u, 0u, 500u);
    /* Truncated 0x3E/0x07 (plen=10) & 0x3E/0x03 (plen=9) -> must be ignored safely */
    uint8_t bad_dle[12] = { ICCOA_HCI_EVT_LE_META, 10u, ICCOA_HCI_LE_SUBEVT_DATA_LEN_CHG, 0 };
    uint8_t bad_cu[11]  = { ICCOA_HCI_EVT_LE_META, 9u,  ICCOA_HCI_LE_SUBEVT_CONN_UPDATE,  0 };
    mock_push_evt(&m, bad_dle, sizeof(bad_dle));
    mock_push_evt(&m, bad_cu, sizeof(bad_cu));
    drain_engine(ctx);

    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.dle_events_rx == 1u && st.conn_update_events_rx == 1u,
               "Valid 0x3E/0x07 and 0x3E/0x03 events must each increment telemetry once (truncated ignored)");

    /* Negotiate MTU=512 and clear its 1 ACL packet before 6-frag Notify burst */
    uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
    mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);
    uint16_t h_one = h1, c_one = 1u;
    mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
    m.ctrl_inflight         = 0u;
    m.max_observed_inflight = 0u;
    drain_engine(ctx);

    /* 3. Under le_pkts=8, 6-frag ...9102 Notify (via WRITE_CMD 0x52) MUST stay <= 2 inflight,
     *    trigger >= 2 0x13 flow waits, and emit 'Notify ACKed' ONLY when final 0x13 hits inflight=0! */
    m.hook_calls     = 0u;
    m.on_acl_tx_hook = hook_v205_paced_2pkt_leave_tail;

    uint32_t acl_before = m.acl_tx_count;
    const char *s26_write =
        "{\"id\":\"s26v205\",\"model\":\"SM-S9480\",\"name\":\"Galaxy S26 Ultra\","
        "\"pinCodeOrAuthentication\":\"123456\",\"band\":1,\"type\":1002}";
    uint8_t wp[256];
    wp[0] = ICCOA_ATT_OP_WRITE_CMD; /* 0x52: no WriteRsp -> exact 6 fragments for ...9102 Notify */
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, s26_write, strlen(s26_write));
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(s26_write), 27u);
    drain_engine(ctx);

    uint32_t burst_acl = m.acl_tx_count - acl_before;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(burst_acl == 6u, "Expected exact 6 LE ACL fragments for ...9102 Notify at le_mtu=27");
    TEST_CHECK(m.max_observed_inflight == 2u, "Peak inflight under le_pkts=8 MUST be clamped to <= 2!");
    TEST_CHECK(st.acl_flow_waits == 2u, "6-frag Notify at le_win=2 must trigger exactly 2 flow-control waits");
    TEST_CHECK(st.le_acl_inflight == 2u && st.union_notifies_acked == 0u,
               "Final 2 frags still inflight -> Notify ACKed must wait until inflight reaches 0");

    /* Partial 0x13 (1 of 2 returned) -> inflight=1, still NOT ACKed */
    mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
    m.ctrl_inflight = 1u;
    drain_engine(ctx);
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.le_acl_inflight == 1u && st.union_notifies_acked == 0u,
               "Partial 0x13 (inflight=1) must NOT prematurely emit Notify ACKed");

    /* Final 0x13 (inflight 1 -> 0) -> MUST emit 'Notify ACKed by controller' */
    mock_inject_ncp_multi(&m, 1u, &h_one, &c_one);
    m.ctrl_inflight = 0u;
    drain_engine(ctx);
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.le_acl_inflight == 0u && st.union_notifies_acked == 1u,
               "Final 0x13 bringing inflight=0 MUST trigger Notify ACKed telemetry");

    /* 4. Disconnect while Notify ACK is pending -> clears tracking flag so next connection never false-fires! */
    m.hook_calls = 0u;
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(s26_write), 27u);
    drain_engine(ctx);
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.le_acl_inflight == 2u && st.union_notifies_acked == 1u,
               "2nd Notify should leave 2 frags inflight before disconnect");

    mock_inject_disconnect(&m, h1, 0x13u);
    m.ctrl_inflight  = 0u;
    m.on_acl_tx_hook = NULL;
    drain_engine(ctx);

    const uint16_t h2 = 0x0019u;
    mock_inject_le_connect(&m, h2);
    drain_engine(ctx);
    mock_inject_peer_att(&m, h2, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);
    uint16_t h2_one = h2;
    mock_inject_ncp_multi(&m, 1u, &h2_one, &c_one);
    m.ctrl_inflight = 0u;
    drain_engine(ctx);
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.le_acl_inflight == 0u && st.union_notifies_acked == 1u,
               "Disconnect MUST clear pending Notify ACK tracker (new conn 0x13 must NOT false-fire ACK)");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);

    /* 5. Audit captured INFO log: le_win=2, DLE, conn update, Notify telemetry, ACKed, 0 PSK leak */
    iccoa_log_close();
    FILE *lfp = fopen(tmp_log, "rb");
    TEST_CHECK(lfp != NULL, "v2.0.5 log file not created");
    char lbuf[32768];
    size_t lgot = fread(lbuf, 1, sizeof(lbuf) - 1u, lfp);
    fclose(lfp);
    lbuf[lgot] = '\0';
    (void)remove(tmp_log);
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);

    TEST_CHECK(strstr(lbuf, "le_mtu=27 le_pkts=8 le_win=2 br_mtu=1021 br_pkts=6") != NULL,
               "Init INFO log missing le_win=2");
    TEST_CHECK(strstr(lbuf, "BLE DLE changed: handle=0x0018 tx=251B/2120us rx=251B/2120us") != NULL,
               "0x3E/0x07 DLE INFO log missing");
    TEST_CHECK(strstr(lbuf, "BLE conn update: status=0x00 handle=0x0018 interval=24 latency=0 timeout=500") != NULL,
               "0x3E/0x03 conn update INFO log missing");
    TEST_CHECK(strstr(lbuf, "ATT Exchange MTU: hdl=0x0018 client=512 server=512 -> eff=512") != NULL,
               "ATT Exchange MTU INFO log missing");
    TEST_CHECK(strstr(lbuf, "hdl=0x0018 le_mtu=27 le_win=2 ncp_waits=2") != NULL,
               "Notify sent INFO log missing hdl/le_mtu/le_win/ncp_waits");
    TEST_CHECK(strstr(lbuf, "UnionShare ...9102 Notify ACKed by controller (frags=6 completed, inflight=0)") != NULL,
               "Notify ACKed INFO log missing");
    TEST_CHECK(strstr(lbuf, secret_psk) == NULL, "v2.0.5 log MUST NOT leak plaintext PSK!");
}

/* ============================================================================
 * 17. v2.0.6 QNX 6.6 Bulk OUT Async URB Completion Classifier Coverage
 * ============================================================================ */
static void test_v206_qnx_bulk_out_async_tx_classify(void) {
    bool is_stall = false;
    bool is_unp   = false;

    /* 1. Strict clean completion: CMP + usb_st==0 + st_rc==0 + exact len -> OK */
    int rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                           0, ICCOA_BLE_USBD_STATUS_CMP,
                                           31u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_OK && !is_stall && !is_unp,
               "Exact CMP Bulk OUT completion must return ICCOA_OK");

    /* 2. Short transfer (xfer_len != req_len) -> ICCOA_ERR_IO */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       0, ICCOA_BLE_USBD_STATUS_CMP,
                                       27u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_IO && !is_stall && !is_unp,
               "Short Bulk OUT xfer must map to ICCOA_ERR_IO");

    /* 3. Unfinished / INPROG (EBUSY=16) race -> ICCOA_ERR_IO (never false OK) */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       16, ICCOA_BLE_USBD_STATUS_INPROG,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_IO && !is_stall && !is_unp,
               "EBUSY/INPROG must NEVER succeed");

    /* 4. STALL (CMP_ERR | STALL = 0x02000004, usbd_urb_status returns EIO=5) -> ICCOA_ERR_IO + stall flag */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       5, ICCOA_BLE_USBD_STATUS_CMP_ERR | ICCOA_BLE_USBD_STATUS_STALL,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_IO && is_stall && !is_unp,
               "CMP_ERR|STALL must flag stall and return ICCOA_ERR_IO");

    /* 5. io-usb native TIMEOUT (0x04000000 & 0x06000000, st_rc=ETIMEDOUT=260) -> ICCOA_ERR_TIMEOUT */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       260, ICCOA_BLE_USBD_STATUS_TIMEOUT,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_TIMEOUT && !is_stall && !is_unp,
               "USBD_STATUS_TIMEOUT must map to ICCOA_ERR_TIMEOUT");

    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       260, ICCOA_BLE_USBD_STATUS_CMP_ERR | ICCOA_BLE_USBD_STATUS_TIMEOUT,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_TIMEOUT && !is_stall && !is_unp,
               "CMP_ERR|TIMEOUT (0x06000000) must map to ICCOA_ERR_TIMEOUT");

    /* 6. Guard timeout + usbd_abort_pipe callback (CMP_ERR | ABORTED = 0x0A000000) -> ICCOA_ERR_TIMEOUT */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, true,
                                       4, ICCOA_BLE_USBD_STATUS_CMP_ERR | ICCOA_BLE_USBD_STATUS_ABORTED,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_TIMEOUT && !is_stall && !is_unp,
               "Guard-timeout abort completion must map to ICCOA_ERR_TIMEOUT");

    /* 7. Guard timeout where callback still in-flight (attached=true) -> ICCOA_ERR_TIMEOUT */
    rc = iccoa_ble_qnx_acl_tx_classify(false, true, true, false, true,
                                       -1, 0u, 0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_TIMEOUT && !is_stall && !is_unp,
               "Stuck in-flight URB while attached must map to ICCOA_ERR_TIMEOUT");

    /* 8. DEV_NOANSWER (0x02000005, st_rc=ENODEV=19) -> ICCOA_ERR_USB_UNPLUGGED */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, true, false, false,
                                       19, ICCOA_BLE_USBD_STATUS_CMP_ERR | ICCOA_BLE_USBD_STATUS_DEV_NOANSWER,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_USB_UNPLUGGED && !is_stall && is_unp,
               "DEV_NOANSWER must map to ICCOA_ERR_USB_UNPLUGGED");

    /* 9. Hot-unplug mid-wait (!attached, still in-flight) -> ICCOA_ERR_USB_UNPLUGGED */
    rc = iccoa_ble_qnx_acl_tx_classify(false, true, false, false, false,
                                       -1, 0u, 0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_USB_UNPLUGGED && !is_stall && is_unp,
               "Hot-unplug wake while URB still in-flight must map to ICCOA_ERR_USB_UNPLUGGED");

    /* 10. Shutdown/closing with ABORTED -> ICCOA_ERR_USB_UNPLUGGED */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, false, true, false,
                                       4, ICCOA_BLE_USBD_STATUS_CMP_ERR | ICCOA_BLE_USBD_STATUS_ABORTED,
                                       0u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_ERR_USB_UNPLUGGED && !is_stall && is_unp,
               "Detach/closing ABORTED must map to ICCOA_ERR_USB_UNPLUGGED");

    /* 11. Completed cleanly just as unplug began -> ICCOA_OK */
    rc = iccoa_ble_qnx_acl_tx_classify(true, false, false, false, false,
                                       0, ICCOA_BLE_USBD_STATUS_CMP,
                                       31u, 31u, &is_stall, &is_unp);
    TEST_CHECK(rc == ICCOA_OK,
               "Already-completed CMP URB must still report ICCOA_OK");
}

/* ============================================================================
 * 18. v2.0.7 Trusted Paired Peer PIN-less Auto-Reconnect, {...} Auth & Hub Sync
 * ============================================================================ */
static void test_v207_trusted_ids_auto_reconnect_and_obj_auth(void) {
    /* 18a. JSON parser must support pinCodeOrAuthentication as raw {...} object, null, or omitted */
    iccoa_ble_client_info_t ci;
    const char *obj_auth_json =
        "{\"id\":\"s26u01\",\"model\":\"SM-S9480\",\"name\":\"SamsungAuto\",\"pinCodeOrAuthentication\":{\"authCode\":\"xyz999\",\"ts\":123},\"band\":1,\"type\":1002}";
    TEST_CHECK(iccoa_ble_parse_client_info_json(obj_auth_json, strlen(obj_auth_json), &ci) == ICCOA_OK,
               "parse {...} object pinCodeOrAuthentication failed");
    TEST_CHECK(strcmp(ci.id, "s26u01") == 0 &&
               strstr(ci.pin_or_auth, "{\"authCode\":\"xyz999\"") != NULL &&
               ci.band == 1 && ci.type == 1002,
               "parsed {...} object auth fields mismatch");
    TEST_CHECK(iccoa_ble_verify_client_pin(ci.pin_or_auth, "123456"),
               "parsed {...} object auth must pass verify");

    /* Exact S26U secondary reconnect format: omits pinCodeOrAuthentication completely */
    const char *s26_reconn_json =
        "{\"id\":\"abc123\",\"model\":\"SM-S9480\",\"name\":\"SamsungAuto_dcd\",\"band\":1,\"mac\":\"62:b4:a2:c5:c2:02\",\"type\":1002}";
    TEST_CHECK(iccoa_ble_parse_client_info_json(s26_reconn_json, strlen(s26_reconn_json), &ci) == ICCOA_OK,
               "parse S26U reconnect JSON (omitted PIN) failed");
    TEST_CHECK(strcmp(ci.id, "abc123") == 0 && ci.pin_or_auth[0] == '\0',
               "omitted PIN must yield empty pin_or_auth with preserved id");

    /* Pure verifier truth table */
    const char *trusted_list[] = { "abc123", "dev_02" };
    bool is_trusted = false;
    TEST_CHECK(iccoa_ble_verify_client_pin_ex("", "123456", "abc123", trusted_list, 2u, &is_trusted) &&
               is_trusted == true,
               "Trusted peer with empty PIN MUST be accepted for auto-reconnect");
    TEST_CHECK(!iccoa_ble_verify_client_pin_ex("", "123456", "stranger", trusted_list, 2u, &is_trusted) &&
               is_trusted == false,
               "Unknown stranger with empty PIN MUST be rejected");
    TEST_CHECK(!iccoa_ble_verify_client_pin_ex("000000", "123456", "abc123", trusted_list, 2u, &is_trusted) &&
               is_trusted == false,
               "Trusted peer sending WRONG PIN MUST still be rejected");
    TEST_CHECK(iccoa_ble_verify_client_pin_ex("123456", "123456", "stranger", trusted_list, 2u, &is_trusted) &&
               is_trusted == false,
               "First-time peer with valid 123456 PIN MUST pass");

    /* 18b. Pure iccoa_sync JSON serializer includes "trusted_ids":[...] */
    iccoa_ble_wifi_creds_t w;
    memset(&w, 0, sizeof(w));
    snprintf(w.car_name, sizeof(w.car_name), "VW Touareg");
    snprintf(w.ssid, sizeof(w.ssid), "VW_WLAN_8777");
    snprintf(w.psk, sizeof(w.psk), "TestPass1234");
    snprintf(w.bssid, sizeof(w.bssid), "02:00:00:00:00:00");
    snprintf(w.ip, sizeof(w.ip), "10.174.189.1");
    w.port = 57209u;
    w.freq_mhz = 2437u;
    const uint8_t cid[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    char jbuf[1024];
    int jlen = iccoa_ble_hub_build_sync_json_ex(&w, cid, true, 50442u, true, false,
                                                trusted_list, 2u, jbuf, sizeof(jbuf));
    TEST_CHECK(jlen > 0 &&
               strstr(jbuf, "\"trusted_ids\":[\"abc123\",\"dev_02\"]") != NULL,
               "iccoa_sync JSON must include trusted_ids array");

    /* 18c. Direct USB GATT ...9101 end-to-end: trusted auto-reconnect vs stranger vs wrong PIN vs {...} */
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    cfg.hub_port_file[0] = '\0';
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_8777");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "TrustedKey998877");

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_client_info = rec_on_client;
    cbs.on_notify_sent = rec_on_notify;
    cbs.user           = &rec;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
    TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "Direct USB init failed");
    TEST_CHECK(iccoa_ble_hci_set_trusted_ids(ctx, trusted_list, 2u) == ICCOA_OK, "set_trusted_ids failed");

    const uint16_t h1 = 0x00A1u;
    mock_inject_le_connect(&m, h1);
    drain_engine(ctx);
    uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
    mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);

    uint8_t wp[512];
    /* Stranger omits PIN -> MUST reject */
    const char *stranger_reconn =
        "{\"id\":\"evil99\",\"model\":\"Stranger\",\"name\":\"NoPin\",\"band\":1,\"type\":1002}";
    wp[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, stranger_reconn, strlen(stranger_reconn));
    uint32_t tx0 = m.att_tx_count;
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(stranger_reconn), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx0 && rec.notify_calls == 0,
               "Stranger omitting PIN must NOT get ...9102 Notify");

    /* Trusted peer sends WRONG PIN "999999" -> MUST reject */
    const char *trusted_wrong_pin =
        "{\"id\":\"abc123\",\"model\":\"S26U\",\"pinCodeOrAuthentication\":\"999999\",\"band\":1,\"type\":1002}";
    memcpy(wp + 3u, trusted_wrong_pin, strlen(trusted_wrong_pin));
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(trusted_wrong_pin), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count == tx0 && rec.notify_calls == 0,
               "Trusted peer with wrong PIN must still be rejected");

    /* Trusted peer omits PIN (S26U secondary reconnect) -> MUST accept & emit ...9102 Notify! */
    memcpy(wp + 3u, s26_reconn_json, strlen(s26_reconn_json));
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(s26_reconn_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(m.att_tx_count > tx0 && rec.client_calls == 1 && rec.notify_calls == 1 &&
               strstr(rec.last_server_json, "TrustedKey998877") != NULL,
               "Trusted peer omitting PIN must emit ...9102 Notify");

    /* Peer with unquoted {...} JSON object pinCodeOrAuthentication -> MUST accept & emit ...9102! */
    memcpy(wp + 3u, obj_auth_json, strlen(obj_auth_json));
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(obj_auth_json), 27u);
    drain_engine(ctx);
    TEST_CHECK(rec.client_calls == 2 && rec.notify_calls == 2,
               "Unquoted {...} pinCodeOrAuthentication must emit ...9102 Notify");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);

    /* 18d. BT Hub mode: iccoa_ble_hci_set_trusted_ids() immediately pushes iccoa_sync with trusted_ids! */
    uint16_t hub_port = 0u;
    test_sock_t hub_sock = test_udp_bind_loopback(0u, &hub_port);
    TEST_CHECK(hub_sock != TEST_INVALID_SOCK && hub_port != 0u, "mock hub bind failed");
    const char *port_file = "build/host/test_v207_trusted_hub.port";
    TEST_CHECK(test_write_hub_port_file(port_file, hub_port, 12345, iccoa_time_ms() / 1000ULL, "aa:bb:cc:dd:ee:07"),
               "failed to write hub port file");

    mock_rtl_ctrl_t mh;
    mock_init(&mh, 0x64CDu, 1u);
    mh.ready = false;
    iccoa_ble_hci_config_t hcfg;
    iccoa_ble_hci_config_init_defaults(&hcfg);
    snprintf(hcfg.hub_port_file, sizeof(hcfg.hub_port_file), "%s", port_file);
    hcfg.hub_reply_port       = 0u;
    hcfg.hub_sync_interval_ms = 5000u;

    iccoa_ble_hci_t *hctx = iccoa_ble_hci_create(mock_as_lifecycle_transport(&mh), &hcfg, NULL);
    TEST_CHECK(hctx != NULL && iccoa_ble_hci_start(hctx) == ICCOA_OK, "hub ble start failed");
    char rx_sync[2048];
    uint16_t from_port = 0u;
    int rlen = test_udp_recv_wait(hub_sock, rx_sync, sizeof(rx_sync), &from_port, 1500u);
    TEST_CHECK(rlen > 0 && strstr(rx_sync, "\"trusted_ids\":[]") != NULL,
               "Initial Hub sync must include empty trusted_ids");

    /* Now simulate new peer paired -> set_trusted_ids MUST immediately transmit updated iccoa_sync! */
    TEST_CHECK(iccoa_ble_hci_set_trusted_ids(hctx, trusted_list, 2u) == ICCOA_OK,
               "set_trusted_ids in Hub mode failed");
    rlen = test_udp_recv_wait(hub_sock, rx_sync, sizeof(rx_sync), &from_port, 1500u);
    TEST_CHECK(rlen > 0 && strstr(rx_sync, "\"trusted_ids\":[\"abc123\",\"dev_02\"]") != NULL,
               "set_trusted_ids in Hub mode must immediately push updated trusted_ids to Hub");

    (void)iccoa_ble_hci_shutdown(hctx);
    iccoa_ble_hci_destroy(hctx);
    mock_destroy(&mh);
    test_udp_close(&hub_sock);
    (void)remove(port_file);
}

static void test_v2017_vivo_contest_push_pin(void) {
    /* 19a. Pure matcher strict checks */
    iccoa_ble_client_info_t ci;
    memset(&ci, 0, sizeof(ci));
    snprintf(ci.id, sizeof(ci.id), "c39cd3");
    snprintf(ci.model, sizeof(ci.model), "Mini");
    snprintf(ci.name, sizeof(ci.name), "ConTest_53b");
    snprintf(ci.pin_or_auth, sizeof(ci.pin_or_auth), "739184");
    TEST_CHECK(iccoa_ble_is_vivo_push_pin_flow(&ci), "vivo ConTest 6-char pin must match");

    /* Alphanumeric 6-char code also allowed */
    snprintf(ci.pin_or_auth, sizeof(ci.pin_or_auth), "aB3x9Z");
    TEST_CHECK(iccoa_ble_is_vivo_push_pin_flow(&ci), "alphanumeric 6-char pin must match");

    /* Negative guards: wrong name, empty id/model, wrong length, special chars */
    snprintf(ci.name, sizeof(ci.name), "SamsungS26");
    TEST_CHECK(!iccoa_ble_is_vivo_push_pin_flow(&ci), "non-ConTest name must NOT match");
    snprintf(ci.name, sizeof(ci.name), "ConTest_53b");
    ci.id[0] = '\0';
    TEST_CHECK(!iccoa_ble_is_vivo_push_pin_flow(&ci), "empty id must NOT match");
    snprintf(ci.id, sizeof(ci.id), "c39cd3");
    ci.model[0] = '\0';
    TEST_CHECK(!iccoa_ble_is_vivo_push_pin_flow(&ci), "empty model must NOT match");
    snprintf(ci.model, sizeof(ci.model), "Mini");
    snprintf(ci.pin_or_auth, sizeof(ci.pin_or_auth), "12345");
    TEST_CHECK(!iccoa_ble_is_vivo_push_pin_flow(&ci), "5-char pin must NOT match");
    snprintf(ci.pin_or_auth, sizeof(ci.pin_or_auth), "123-56");
    TEST_CHECK(!iccoa_ble_is_vivo_push_pin_flow(&ci), "non-alnum pin must NOT match");

    /* 19b. End-to-end BLE ...9101 -> ...9102 notification with vivo ConTest push-PIN */
    mock_rtl_ctrl_t m;
    mock_init(&m, 0x64CDu, 1u);

    iccoa_ble_hci_config_t cfg;
    iccoa_ble_hci_config_init_defaults(&cfg);
    cfg.hub_port_file[0] = '\0';
    snprintf(cfg.wifi.ssid, sizeof(cfg.wifi.ssid), "VW_WLAN_4677");
    snprintf(cfg.wifi.psk, sizeof(cfg.wifi.psk), "SecretVivoPsk!");
    snprintf(cfg.wifi.wifi_pin, sizeof(cfg.wifi.wifi_pin), "123456");

    cb_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    iccoa_ble_hci_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_client_info = rec_on_client;
    cbs.on_notify_sent = rec_on_notify;
    cbs.user           = &rec;

    iccoa_ble_hci_t *ctx = iccoa_ble_hci_create(mock_as_transport(&m), &cfg, &cbs);
    TEST_CHECK(ctx != NULL && iccoa_ble_hci_init(ctx) == ICCOA_OK, "init failed");

    const uint16_t h1 = 0x0018u;
    mock_inject_le_connect(&m, h1);
    drain_engine(ctx);
    uint8_t mtu_req[3] = { ICCOA_ATT_OP_EXCHANGE_MTU_REQ, 0x00, 0x02 };
    mock_inject_peer_att(&m, h1, mtu_req, sizeof(mtu_req), 27u);
    drain_engine(ctx);

    const char *vivo_json =
        "{\"id\":\"c39cd3\",\"model\":\"Mini\",\"name\":\"ConTest_53b\","
        "\"pinCodeOrAuthentication\":\"739184\",\"band\":1,\"type\":1002}";
    uint8_t wp[512];
    wp[0] = ICCOA_ATT_OP_WRITE_CMD;
    iccoa_wr_le16(wp + 1u, ICCOA_BLE_HDL_UNION_RX_VAL);
    memcpy(wp + 3u, vivo_json, strlen(vivo_json));
    mock_inject_peer_att(&m, h1, wp, 3u + strlen(vivo_json), 27u);
    drain_engine(ctx);

    iccoa_ble_hci_stats_t st;
    iccoa_ble_hci_get_stats(ctx, &st);
    TEST_CHECK(st.pin_rejects == 0u && st.server_notifies_tx == 1u,
               "vivo ConTest push-PIN must pass and emit ...9102 notification");
    TEST_CHECK(rec.client_calls == 1 && strcmp(rec.last_client.pin_or_auth, "739184") == 0,
               "callback must receive pushed 6-char pin for AUTH alt_pin fallback");

    iccoa_ble_hci_destroy(ctx);
    mock_destroy(&m);
}

int main(void) {
    iccoa_log_init(NULL, ICCOA_LOG_WARN, true);
    printf("============================================================\n");
    printf("  touareg-iccoa RTL8761B USB-HCI + UnionShare BLE Test Suite\n");
    printf("============================================================\n");

    RUN_TEST(test_usb_dongle_whitelist_and_epatch_parser);
    RUN_TEST(test_cold_boot_epatch_download_0x8761);
    RUN_TEST(test_warm_restart_skip_0x64cd);
    RUN_TEST(test_adv_scanrsp_bytes_and_hot_update);
    RUN_TEST(test_att_discovery_samsung_and_xiaomi_flows);
    RUN_TEST(test_pause_resume_and_shutdown_protection);
    RUN_TEST(test_rom_ver0_ext_override_and_worker_thread);
    RUN_TEST(test_p0_regressions_bssid_privacy_hotplug_adv_retry_race);
    RUN_TEST(test_bt_hub_probe_and_json_codec);
    RUN_TEST(test_bt_hub_udp_proxy_handshake_client_info_and_privacy);
    RUN_TEST(test_bt_hub_dynamic_yield_and_offline_fallback_to_direct_usb);
    RUN_TEST(test_bt_hub_cold_release_and_contested_startup_handover);
    RUN_TEST(test_v203_wireless_pin_gate_and_hub_sync_pin);
    RUN_TEST(test_v204_le_acl_flow_control_ncp_deferred_and_errors);
    RUN_TEST(test_v204_p1_connected_pause_and_inflight_prereserve_rollback);
    RUN_TEST(test_v205_le_evt_mask_2pkt_window_dle_conn_update_and_ack);
    RUN_TEST(test_v206_qnx_bulk_out_async_tx_classify);
    RUN_TEST(test_v207_trusted_ids_auto_reconnect_and_obj_auth);
    RUN_TEST(test_v2017_vivo_contest_push_pin);

    printf("============================================================\n");
    printf("  RESULT: %d passed, %d failed\n", g_pass, g_fail);
    printf("============================================================\n");
    return (g_fail == 0) ? 0 : 1;
}
