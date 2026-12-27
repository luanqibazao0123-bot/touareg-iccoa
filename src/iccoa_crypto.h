/**
 * @file iccoa_crypto.h
 * @brief ICCOA CarLink cryptography, persistent identity/peer store, and
 *        AUTH handshake state machine built on pure C11 + mbedTLS 3.6.2 LTS.
 *
 * Algorithms (100% standard, zero proprietary binary dependencies):
 *   - NIST P-256 (secp256r1) long-term ECDSA identity & ephemeral ECDH
 *   - Raw 64-byte uncompressed public key encoding (X[32] || Y[32], no 0x04 prefix)
 *   - PIN HMAC-SHA256: HMAC-SHA256(SHA256(nonce_ctx || pin), data)
 *   - ECDSA-SHA256 ASN.1 DER signatures
 *   - Session key derivation: HKDF-SHA256(ikm=ECDH_Z, salt=SHA256(Na||Nb), info="session_key", len=16)
 *   - Multi-segment AES-128-GCM framing (0-byte body passes through unencrypted!)
 */
#ifndef ICCOA_CRYPTO_H
#define ICCOA_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Key & crypto sizing constants */
#define ICCOA_P256_PRIV_LEN      32u
#define ICCOA_P256_PUB_RAW_LEN   64u   /* X(32B) || Y(32B) */
#define ICCOA_P256_SHARED_LEN    32u
#define ICCOA_ECDSA_SIG_MAX_LEN  80u   /* DER P-256 sig is <= 72B */
#define ICCOA_NONCE_LEN          32u
#define ICCOA_SHA256_LEN         32u
#define ICCOA_HMAC_LEN           32u
#define ICCOA_SESSION_KEY_LEN    16u
#define ICCOA_GCM_IV_LEN         12u
#define ICCOA_GCM_TAG_LEN        16u
#define ICCOA_GCM_FRAME_OVERHEAD (4u + ICCOA_GCM_IV_LEN + 4u + ICCOA_GCM_TAG_LEN) /* 36B */

#define ICCOA_MAX_PEERS          16u
#define ICCOA_PEER_ID_MAX_LEN    128u

/* Opaque RNG state wrapper (forward-declared to keep mbedTLS headers private) */
typedef struct iccoa_crypto_rng iccoa_crypto_rng_t;

/* Raw NIST P-256 keypair in memory */
typedef struct iccoa_p256_keypair {
    uint8_t priv[ICCOA_P256_PRIV_LEN];     /* 32B big-endian scalar d */
    uint8_t pub[ICCOA_P256_PUB_RAW_LEN];   /* 64B big-endian X || Y */
    bool    has_priv;
    bool    has_pub;
} iccoa_p256_keypair_t;

/* Saved paired phone entry (for quick reconnect) */
typedef struct iccoa_peer_record {
    uint8_t  device_id[ICCOA_PEER_ID_MAX_LEN];
    size_t   device_id_len;
    uint8_t  auth_pk[ICCOA_P256_PUB_RAW_LEN];
    char     model[64];
    uint64_t last_seen_sec;
} iccoa_peer_record_t;

/* Persistent crypto context (car_id + car long-term key + paired phones + CSPRNG) */
typedef struct iccoa_crypto_ctx {
    iccoa_crypto_rng_t  *rng;
    char                 persist_dir[256];
    uint8_t              car_id_bytes[6];
    iccoa_p256_keypair_t car_auth_key;
    iccoa_peer_record_t  peers[ICCOA_MAX_PEERS];
    size_t               peer_count;
    int32_t              last_peer_idx;    /* -1 if none */
    uint64_t             peers_gen;        /* Incremented on load/save/delete for BLE trusted_ids sync */
} iccoa_crypto_ctx_t;

/* ============================================================================
 * 1. Lifecycle, CSPRNG & Persistence (/mnt/persist_new/vw_iccoa/)
 * ============================================================================ */

int  iccoa_crypto_init(iccoa_crypto_ctx_t *ctx, const char *persist_dir);
void iccoa_crypto_free(iccoa_crypto_ctx_t *ctx);

/* Fill buffer with cryptographically secure random bytes */
int  iccoa_crypto_random(iccoa_crypto_ctx_t *ctx, uint8_t *out, size_t len);

/* Load or generate & persist car_id.bin, car_key.bin, peers.bin */
int  iccoa_crypto_load_or_create_identity(iccoa_crypto_ctx_t *ctx, iccoa_config_t *cfg);
int  iccoa_crypto_load_peers(iccoa_crypto_ctx_t *ctx);
int  iccoa_crypto_save_peers(const iccoa_crypto_ctx_t *ctx);

/* Multi-device peer lookup / upsert / delete */
int  iccoa_crypto_find_peer(const iccoa_crypto_ctx_t *ctx,
                            const uint8_t *device_id, size_t device_id_len,
                            iccoa_peer_record_t *out_rec, int32_t *out_idx);
int  iccoa_crypto_save_peer(iccoa_crypto_ctx_t *ctx,
                            const uint8_t *device_id, size_t device_id_len,
                            const uint8_t auth_pk[ICCOA_P256_PUB_RAW_LEN],
                            const char *model);
int  iccoa_crypto_delete_peer(iccoa_crypto_ctx_t *ctx,
                              const uint8_t *device_id, size_t device_id_len);

/* Read-only export of all paired peer device_id strings (up to max_ids / ICCOA_MAX_PEERS)
 * for BLE trusted_ids fast auto-reconnect sync; returns number of IDs written. */
size_t   iccoa_crypto_list_peer_ids(const iccoa_crypto_ctx_t *ctx,
                                    char out_ids[][64],
                                    size_t max_ids);
uint64_t iccoa_crypto_get_peers_gen(const iccoa_crypto_ctx_t *ctx);

/* ============================================================================
 * 2. Low-Level Primitives (P-256, PIN HMAC, ECDSA DER, ECDH, HKDF, AES-GCM)
 * ============================================================================ */

/* Wired PIN = Base64(car_id_6b) -> 8 ASCII chars + NUL */
void iccoa_crypto_calc_usb_pin(const uint8_t car_id_6b[6], char out_pin[9]);

/* Generate a 6-byte car_id whose standard Base64(car_id_6b) USB PIN is guaranteed
 * to contain ONLY [0-9A-Za-z] (no '+', '/', '='), preventing strict OEM PIN parsers
 * (e.g. vivo/iQOO OriginOS 6) from rejecting newly persisted head units while keeping
 * 100% compatibility with existing car_id.bin files and Base64(car_id) contract. */
int  iccoa_crypto_generate_safe_car_id(iccoa_crypto_ctx_t *ctx, uint8_t out_car_id[6]);

/* SHA-256 over up to 2 concatenated chunks */
int  iccoa_crypto_sha256(const uint8_t *data, size_t len, uint8_t out[ICCOA_SHA256_LEN]);
int  iccoa_crypto_sha256_concat2(const uint8_t *a, size_t a_len,
                                 const uint8_t *b, size_t b_len,
                                 uint8_t out[ICCOA_SHA256_LEN]);

/* PIN HMAC-SHA256: HMAC-SHA256(SHA256(nonce_ctx || pin), data) */
int  iccoa_crypto_pin_hmac(const uint8_t *pin, size_t pin_len,
                           const uint8_t *nonce_ctx, size_t nonce_ctx_len,
                           const uint8_t *data, size_t data_len,
                           uint8_t out_hmac[ICCOA_HMAC_LEN]);

/* Constant-time byte compare (returns true iff equal) */
bool iccoa_crypto_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

/* NIST P-256 key generation, validation, and raw 64B import/export */
int  iccoa_crypto_p256_gen_keypair(iccoa_crypto_ctx_t *ctx, iccoa_p256_keypair_t *kp);
int  iccoa_crypto_p256_from_priv(iccoa_crypto_ctx_t *ctx,
                                 const uint8_t priv[ICCOA_P256_PRIV_LEN],
                                 iccoa_p256_keypair_t *kp);
int  iccoa_crypto_p256_validate_pub(const uint8_t pub_raw[ICCOA_P256_PUB_RAW_LEN]);

/* ECDSA-SHA256 ASN.1 DER sign & verify */
int  iccoa_crypto_ecdsa_sign(iccoa_crypto_ctx_t *ctx,
                             const iccoa_p256_keypair_t *signer,
                             const uint8_t *msg, size_t msg_len,
                             uint8_t *sig_der, size_t sig_cap, size_t *sig_len);
int  iccoa_crypto_ecdsa_verify(const uint8_t pub_raw[ICCOA_P256_PUB_RAW_LEN],
                               const uint8_t *msg, size_t msg_len,
                               const uint8_t *sig_der, size_t sig_len);

/* Ephemeral P-256 ECDH shared secret (32B big-endian X coordinate) */
int  iccoa_crypto_ecdh_shared(iccoa_crypto_ctx_t *ctx,
                              const iccoa_p256_keypair_t *local_eph,
                              const uint8_t peer_eph_pub[ICCOA_P256_PUB_RAW_LEN],
                              uint8_t out_secret[ICCOA_P256_SHARED_LEN]);

/* Session key derivation: HKDF-SHA256(ikm=shared, salt=SHA256(Na||Nb), info="session_key", 16B) */
int  iccoa_crypto_derive_session_key(const uint8_t shared_secret[ICCOA_P256_SHARED_LEN],
                                     const uint8_t client_nonce[ICCOA_NONCE_LEN],
                                     const uint8_t server_nonce[ICCOA_NONCE_LEN],
                                     uint8_t out_key[ICCOA_SESSION_KEY_LEN]);

/* AES-128-GCM framed payload encrypt / decrypt:
 *   Format: repeated [u32be(iv_len) || iv || u32be(ct_len+16) || ct || tag(16)]
 *   CRITICAL: 0-byte body passes through unencrypted (*out_len = 0)! */
int  iccoa_gcm_encrypt_payload(iccoa_crypto_ctx_t *ctx,
                               const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                               const uint8_t *pt, size_t pt_len,
                               uint8_t *out, size_t out_cap, size_t *out_len);
int  iccoa_gcm_encrypt_payload_with_iv(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                                       const uint8_t *iv, size_t iv_len,
                                       const uint8_t *pt, size_t pt_len,
                                       uint8_t *out, size_t out_cap, size_t *out_len);
int  iccoa_gcm_decrypt_payload(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                               const uint8_t *in, size_t in_len,
                               uint8_t *out, size_t out_cap, size_t *out_len);

/* Full UCar message body encrypt/decrypt (updates 20B header total_len & CRC-16/ARC;
 * 0-byte body e.g. ACK / Disconnect passes through untouched!) */
int  iccoa_ucar_encrypt_message(iccoa_crypto_ctx_t *ctx,
                                const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                                const uint8_t *plain_msg, size_t plain_len,
                                uint8_t *out_msg, size_t out_cap, size_t *out_len);
int  iccoa_ucar_decrypt_message(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                                const uint8_t *enc_msg, size_t enc_len,
                                uint8_t *out_msg, size_t out_cap, size_t *out_len);

/* v1.5 P0-2: Session-level cached mbedtls_gcm_context management & diagnostics */
void iccoa_crypto_gcm_cache_clear(void);
void iccoa_crypto_gcm_cache_get_stats(uint64_t *enc_hits, uint64_t *enc_misses,
                                      uint64_t *dec_hits, uint64_t *dec_misses);

/* ============================================================================
 * 3. High-Level Server (Car) AUTH Handshake State Machine
 * ============================================================================ */

typedef struct iccoa_auth_session {
    iccoa_crypto_ctx_t *crypto;
    iccoa_config_t      cfg;
    char                pin_override[32];    /* if non-empty, overrides cfg.usb_pin */
    char                alt_pin_override[32];/* optional secondary PIN (e.g. vivo BLE push-PIN) */

    bool                has_session_key;
    uint8_t             session_key[ICCOA_SESSION_KEY_LEN];
    bool                confirmed;
    bool                was_quick_reconnect;
    int32_t             negotiated_work_modes;

    uint8_t             peer_id[ICCOA_PEER_ID_MAX_LEN];
    size_t              peer_id_len;
    char                peer_model[128];
    char                peer_product_name[128];
    char                connection_info[256];
} iccoa_auth_session_t;

/* ============================================================================
 * 4. Multi-Brand ICCOA Smartphone Identification (unified brand_id with cl_render)
 * ============================================================================ */

typedef enum iccoa_brand_id {
    ICCOA_BRAND_GENERIC    = 0,
    ICCOA_BRAND_SAMSUNG    = 1,
    ICCOA_BRAND_XIAOMI     = 2,
    ICCOA_BRAND_OPPO       = 3,
    ICCOA_BRAND_VIVO       = 4,
    ICCOA_BRAND_HONOR      = 5,
    ICCOA_BRAND_MEIZU      = 6,
    ICCOA_BRAND_FULLSCREEN = 7
} iccoa_brand_id_t;

uint8_t     iccoa_brand_detect(const char *peer_model,
                               const char *peer_product_name,
                               uint16_t last_probed_vid);
const char *iccoa_brand_name(uint8_t brand_id);

int  iccoa_auth_session_init(iccoa_auth_session_t *sess,
                             iccoa_crypto_ctx_t *crypto,
                             const iccoa_config_t *cfg);
void iccoa_auth_session_reset(iccoa_auth_session_t *sess);
void iccoa_auth_session_set_pin(iccoa_auth_session_t *sess, const char *pin);
void iccoa_auth_session_set_alt_pin(iccoa_auth_session_t *sess, const char *alt_pin);

/* Process incoming AUTH_REQUEST (cat=3, method=1) and build complete UCar AUTH_RESPONSE packet */
int  iccoa_auth_handle_request(iccoa_auth_session_t *sess,
                               const iccoa_ucar_header_t *req_hdr,
                               const uint8_t *req_body, size_t req_body_len,
                               uint8_t *resp_pkt, size_t resp_cap, size_t *resp_len);

/* Process incoming AUTH_CONFIRM (cat=3, method=3) */
int  iccoa_auth_handle_confirm(iccoa_auth_session_t *sess,
                               const uint8_t *confirm_body, size_t confirm_body_len);

/* One-stop AUTH channel packet handler (handles method=1 and method=3; sets *resp_len=0 if no reply) */
int  iccoa_auth_handle_packet(iccoa_auth_session_t *sess,
                              const uint8_t *pkt, size_t pkt_len,
                              uint8_t *resp_pkt, size_t resp_cap, size_t *resp_len);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_CRYPTO_H */
