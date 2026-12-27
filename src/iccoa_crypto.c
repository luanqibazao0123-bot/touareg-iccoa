/**
 * @file iccoa_crypto.c
 * @brief ICCOA CarLink cryptography, persistence, and AUTH state machine (mbedTLS 3.6.2).
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <errno.h>
#else
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/aes.h"
#include "mbedtls/bignum.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/gcm.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include "iccoa_crypto.h"

#define TAG "CRYPTO"

struct iccoa_crypto_rng {
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
};

/* v1.5 P0-2: Separate mutex-protected session-level mbedtls_gcm_context caches for
 * encrypt and decrypt, eliminating per-packet mbedtls_gcm_setkey() AES/GHASH table rebuilds
 * (critical during 143~290KB NotifyMusicInfo cover-art bursts on ARMv7). */
typedef struct gcm_cache_slot {
    bool                initialized;
    bool                valid;
    uint8_t             key[ICCOA_SESSION_KEY_LEN];
    mbedtls_gcm_context gcm;
    uint64_t            hits;
    uint64_t            misses;
} gcm_cache_slot_t;

static gcm_cache_slot_t g_enc_gcm_cache;
static gcm_cache_slot_t g_dec_gcm_cache;

#ifdef _WIN32
static INIT_ONCE        g_gcm_locks_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_enc_gcm_mx;
static CRITICAL_SECTION g_dec_gcm_mx;

static BOOL CALLBACK gcm_locks_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_enc_gcm_mx);
    InitializeCriticalSection(&g_dec_gcm_mx);
    return TRUE;
}

static inline void gcm_enc_lock(void) {
    InitOnceExecuteOnce(&g_gcm_locks_once, gcm_locks_init_cb, NULL, NULL);
    EnterCriticalSection(&g_enc_gcm_mx);
}
static inline void gcm_enc_unlock(void) { LeaveCriticalSection(&g_enc_gcm_mx); }

static inline void gcm_dec_lock(void) {
    InitOnceExecuteOnce(&g_gcm_locks_once, gcm_locks_init_cb, NULL, NULL);
    EnterCriticalSection(&g_dec_gcm_mx);
}
static inline void gcm_dec_unlock(void) { LeaveCriticalSection(&g_dec_gcm_mx); }
#else
static pthread_mutex_t g_enc_gcm_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_dec_gcm_mx = PTHREAD_MUTEX_INITIALIZER;
static inline void gcm_enc_lock(void)   { pthread_mutex_lock(&g_enc_gcm_mx); }
static inline void gcm_enc_unlock(void) { pthread_mutex_unlock(&g_enc_gcm_mx); }
static inline void gcm_dec_lock(void)   { pthread_mutex_lock(&g_dec_gcm_mx); }
static inline void gcm_dec_unlock(void) { pthread_mutex_unlock(&g_dec_gcm_mx); }
#endif

static void gcm_slot_reset_locked(gcm_cache_slot_t *slot) {
    if (slot->initialized) {
        mbedtls_gcm_free(&slot->gcm);
        slot->initialized = false;
    }
    mbedtls_platform_zeroize(slot->key, sizeof(slot->key));
    slot->valid = false;
}

static int gcm_slot_prepare_locked(gcm_cache_slot_t *slot,
                                   const uint8_t session_key[ICCOA_SESSION_KEY_LEN]) {
    if (slot->valid && slot->initialized &&
        iccoa_crypto_ct_equal(slot->key, session_key, ICCOA_SESSION_KEY_LEN)) {
        slot->hits++;
        return ICCOA_OK;
    }
    gcm_slot_reset_locked(slot);
    mbedtls_gcm_init(&slot->gcm);
    slot->initialized = true;
    if (mbedtls_gcm_setkey(&slot->gcm, MBEDTLS_CIPHER_ID_AES, session_key, 128u) != 0) {
        gcm_slot_reset_locked(slot);
        return ICCOA_ERR_CRYPTO;
    }
    memcpy(slot->key, session_key, ICCOA_SESSION_KEY_LEN);
    slot->valid = true;
    slot->misses++;
    return ICCOA_OK;
}

void iccoa_crypto_gcm_cache_clear(void) {
    gcm_enc_lock();
    gcm_slot_reset_locked(&g_enc_gcm_cache);
    gcm_enc_unlock();
    gcm_dec_lock();
    gcm_slot_reset_locked(&g_dec_gcm_cache);
    gcm_dec_unlock();
}

void iccoa_crypto_gcm_cache_get_stats(uint64_t *enc_hits, uint64_t *enc_misses,
                                      uint64_t *dec_hits, uint64_t *dec_misses) {
    gcm_enc_lock();
    if (enc_hits)   *enc_hits   = g_enc_gcm_cache.hits;
    if (enc_misses) *enc_misses = g_enc_gcm_cache.misses;
    gcm_enc_unlock();
    gcm_dec_lock();
    if (dec_hits)   *dec_hits   = g_dec_gcm_cache.hits;
    if (dec_misses) *dec_misses = g_dec_gcm_cache.misses;
    gcm_dec_unlock();
}

/* Persistence binary file constants */
#define CAR_ID_MAGIC  "ICID"
#define CAR_KEY_MAGIC "ICPK"
#define PEERS_MAGIC   "ICPR"
#define PERSIST_VER   1u

#define CAR_ID_FILE_SIZE   16u   /* 4 magic + 4 ver + 6 id + 2 crc */
#define CAR_KEY_FILE_SIZE  106u  /* 4 magic + 4 ver + 32 priv + 64 pub + 2 crc */
#define PEERS_HDR_SIZE     18u   /* 4 magic + 4 ver + 4 count + 4 last_idx + 2 crc */
#define PEER_REC_WIRE_SIZE 268u  /* 4 id_len + 128 id + 64 pk + 64 model + 8 ts */

/* ============================================================================
 * Internal Directory & File Helpers
 * ============================================================================ */

static int ensure_dir_exists(const char *dir) {
    if (!dir || dir[0] == '\0') {
        return ICCOA_ERR_INVAL;
    }
    char tmp[300];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) {
        return ICCOA_ERR_OVERFLOW;
    }
    memcpy(tmp, dir, len + 1);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\')) {
        tmp[--len] = '\0';
    }
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            /* Skip Windows drive root like "C:\" */
            if (i == 2 && tmp[1] == ':') {
                continue;
            }
            char saved = tmp[i];
            tmp[i] = '\0';
#ifdef _WIN32
            (void)_mkdir(tmp);
#else
            (void)mkdir(tmp, 0755);
#endif
            tmp[i] = saved;
        }
    }
#ifdef _WIN32
    if (_mkdir(tmp) != 0 && errno != EEXIST) {
        return ICCOA_ERR_IO;
    }
#else
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return ICCOA_ERR_IO;
    }
#endif
    return ICCOA_OK;
}

static int build_path(char *out, size_t out_size, const char *dir, const char *file) {
    if (!dir || dir[0] == '\0' || !file) {
        return ICCOA_ERR_INVAL;
    }
    size_t dlen = strlen(dir);
    char sep = (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\') ? '\0' : '/';
    int n = sep ? snprintf(out, out_size, "%s/%s", dir, file)
                : snprintf(out, out_size, "%s%s", dir, file);
    if (n < 0 || (size_t)n >= out_size) {
        return ICCOA_ERR_OVERFLOW;
    }
    return ICCOA_OK;
}

static int read_entire_file(const char *path, uint8_t *buf, size_t cap, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return ICCOA_ERR_NOT_FOUND;
    }
    size_t total = 0;
    while (total < cap) {
        size_t r = fread(buf + total, 1, cap - total, fp);
        total += r;
        if (r == 0) {
            break;
        }
    }
    int is_eof = feof(fp);
    int has_err = ferror(fp);
    fclose(fp);
    if (has_err) {
        return ICCOA_ERR_IO;
    }
    if (!is_eof && total == cap) {
        return ICCOA_ERR_OVERFLOW;
    }
    *out_len = total;
    return ICCOA_OK;
}

static int write_entire_file(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return ICCOA_ERR_IO;
    }
    size_t wr = (len > 0) ? fwrite(data, 1, len, fp) : 0;
    int flush_rc = fflush(fp);
#ifndef _WIN32
    (void)fsync(fileno(fp));
#endif
    int close_rc = fclose(fp);
    if (wr != len || flush_rc != 0 || close_rc != 0) {
        return ICCOA_ERR_IO;
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 1. Lifecycle & CSPRNG
 * ============================================================================ */

int iccoa_crypto_init(iccoa_crypto_ctx_t *ctx, const char *persist_dir) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->last_peer_idx = -1;
    if (persist_dir && persist_dir[0] != '\0') {
        snprintf(ctx->persist_dir, sizeof(ctx->persist_dir), "%s", persist_dir);
    }

    ctx->rng = (iccoa_crypto_rng_t *)calloc(1, sizeof(iccoa_crypto_rng_t));
    if (!ctx->rng) {
        return ICCOA_ERR_NOMEM;
    }
    mbedtls_entropy_init(&ctx->rng->entropy);
    mbedtls_ctr_drbg_init(&ctx->rng->drbg);

    static const unsigned char pers[] = "touareg_iccoa_p2878_drbg_v1";
    int mrc = mbedtls_ctr_drbg_seed(&ctx->rng->drbg,
                                    mbedtls_entropy_func,
                                    &ctx->rng->entropy,
                                    pers, sizeof(pers) - 1u);
    if (mrc != 0) {
        mbedtls_ctr_drbg_free(&ctx->rng->drbg);
        mbedtls_entropy_free(&ctx->rng->entropy);
        free(ctx->rng);
        ctx->rng = NULL;
        return ICCOA_ERR_CRYPTO;
    }
    return ICCOA_OK;
}

void iccoa_crypto_free(iccoa_crypto_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->rng) {
        mbedtls_ctr_drbg_free(&ctx->rng->drbg);
        mbedtls_entropy_free(&ctx->rng->entropy);
        free(ctx->rng);
        ctx->rng = NULL;
    }
    mbedtls_platform_zeroize(&ctx->car_auth_key, sizeof(ctx->car_auth_key));
    mbedtls_platform_zeroize(ctx->peers, sizeof(ctx->peers));
    ctx->peer_count = 0;
    ctx->last_peer_idx = -1;
    iccoa_crypto_gcm_cache_clear();
}

int iccoa_crypto_random(iccoa_crypto_ctx_t *ctx, uint8_t *out, size_t len) {
    if (!ctx || !ctx->rng || (!out && len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    if (len == 0) {
        return ICCOA_OK;
    }
    if (mbedtls_ctr_drbg_random(&ctx->rng->drbg, out, len) != 0) {
        return ICCOA_ERR_CRYPTO;
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 2. Low-Level Primitives
 * ============================================================================ */

void iccoa_crypto_calc_usb_pin(const uint8_t car_id_6b[6], char out_pin[9]) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!car_id_6b || !out_pin) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t v = ((uint32_t)car_id_6b[i * 3] << 16) |
                     ((uint32_t)car_id_6b[i * 3 + 1] << 8) |
                     (uint32_t)car_id_6b[i * 3 + 2];
        out_pin[i * 4 + 0] = tbl[(v >> 18) & 0x3Fu];
        out_pin[i * 4 + 1] = tbl[(v >> 12) & 0x3Fu];
        out_pin[i * 4 + 2] = tbl[(v >> 6)  & 0x3Fu];
        out_pin[i * 4 + 3] = tbl[v & 0x3Fu];
    }
    out_pin[8] = '\0';
}

bool iccoa_crypto_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    if (!a || !b) {
        return false;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

int iccoa_crypto_sha256(const uint8_t *data, size_t len, uint8_t out[ICCOA_SHA256_LEN]) {
    if (!out || (!data && len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    /* Note: mbedtls_sha256 accepts NULL only if len==0; pass dummy non-NULL for safety */
    static const uint8_t k_empty = 0;
    if (mbedtls_sha256(len > 0 ? data : &k_empty, len, out, 0) != 0) {
        return ICCOA_ERR_CRYPTO;
    }
    return ICCOA_OK;
}

int iccoa_crypto_sha256_concat2(const uint8_t *a, size_t a_len,
                                const uint8_t *b, size_t b_len,
                                uint8_t out[ICCOA_SHA256_LEN]) {
    if (!out || (!a && a_len > 0) || (!b && b_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    int rc = ICCOA_ERR_CRYPTO;
    if (mbedtls_sha256_starts(&sha, 0) == 0 &&
        (a_len == 0 || mbedtls_sha256_update(&sha, a, a_len) == 0) &&
        (b_len == 0 || mbedtls_sha256_update(&sha, b, b_len) == 0) &&
        mbedtls_sha256_finish(&sha, out) == 0) {
        rc = ICCOA_OK;
    }
    mbedtls_sha256_free(&sha);
    return rc;
}

int iccoa_crypto_pin_hmac(const uint8_t *pin, size_t pin_len,
                          const uint8_t *nonce_ctx, size_t nonce_ctx_len,
                          const uint8_t *data, size_t data_len,
                          uint8_t out_hmac[ICCOA_HMAC_LEN]) {
    if (!pin || pin_len == 0 || !out_hmac ||
        (!nonce_ctx && nonce_ctx_len > 0) || (!data && data_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    uint8_t hmac_key[ICCOA_SHA256_LEN];
    int rc = iccoa_crypto_sha256_concat2(nonce_ctx, nonce_ctx_len, pin, pin_len, hmac_key);
    if (rc != ICCOA_OK) {
        return rc;
    }
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) {
        mbedtls_platform_zeroize(hmac_key, sizeof(hmac_key));
        return ICCOA_ERR_CRYPTO;
    }
    static const uint8_t k_empty = 0;
    int mrc = mbedtls_md_hmac(md, hmac_key, sizeof(hmac_key),
                              data_len > 0 ? data : &k_empty, data_len,
                              out_hmac);
    mbedtls_platform_zeroize(hmac_key, sizeof(hmac_key));
    return (mrc == 0) ? ICCOA_OK : ICCOA_ERR_CRYPTO;
}

static int export_kp_raw(const mbedtls_ecp_keypair *kp, iccoa_p256_keypair_t *out, bool include_priv) {
    uint8_t pub65[65];
    size_t olen = 0;
    if (include_priv) {
        if (mbedtls_ecp_write_key_ext(kp, &olen, out->priv, ICCOA_P256_PRIV_LEN) != 0 ||
            olen != ICCOA_P256_PRIV_LEN) {
            return ICCOA_ERR_CRYPTO;
        }
        out->has_priv = true;
    } else {
        out->has_priv = false;
    }
    olen = 0;
    if (mbedtls_ecp_write_public_key(kp, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pub65, sizeof(pub65)) != 0 ||
        olen != 65u || pub65[0] != 0x04u) {
        return ICCOA_ERR_CRYPTO;
    }
    memcpy(out->pub, pub65 + 1, ICCOA_P256_PUB_RAW_LEN);
    out->has_pub = true;
    return ICCOA_OK;
}

int iccoa_crypto_p256_gen_keypair(iccoa_crypto_ctx_t *ctx, iccoa_p256_keypair_t *kp) {
    if (!ctx || !ctx->rng || !kp) {
        return ICCOA_ERR_INVAL;
    }
    memset(kp, 0, sizeof(*kp));
    mbedtls_ecp_keypair mkp;
    mbedtls_ecp_keypair_init(&mkp);
    int rc = ICCOA_ERR_CRYPTO;
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, &mkp,
                            mbedtls_ctr_drbg_random, &ctx->rng->drbg) == 0) {
        rc = export_kp_raw(&mkp, kp, true);
    }
    mbedtls_ecp_keypair_free(&mkp);
    if (rc != ICCOA_OK) {
        mbedtls_platform_zeroize(kp, sizeof(*kp));
    }
    return rc;
}

int iccoa_crypto_p256_from_priv(iccoa_crypto_ctx_t *ctx,
                                const uint8_t priv[ICCOA_P256_PRIV_LEN],
                                iccoa_p256_keypair_t *kp) {
    if (!ctx || !ctx->rng || !priv || !kp) {
        return ICCOA_ERR_INVAL;
    }
    memset(kp, 0, sizeof(*kp));
    mbedtls_ecp_keypair mkp;
    mbedtls_ecp_keypair_init(&mkp);
    int rc = ICCOA_ERR_CRYPTO;
    if (mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, &mkp, priv, ICCOA_P256_PRIV_LEN) == 0 &&
        mbedtls_ecp_keypair_calc_public(&mkp, mbedtls_ctr_drbg_random, &ctx->rng->drbg) == 0) {
        rc = export_kp_raw(&mkp, kp, true);
    }
    mbedtls_ecp_keypair_free(&mkp);
    if (rc != ICCOA_OK) {
        mbedtls_platform_zeroize(kp, sizeof(*kp));
    }
    return rc;
}

static int load_raw_pub_point(mbedtls_ecp_group *grp, mbedtls_ecp_point *Q,
                              const uint8_t pub_raw[ICCOA_P256_PUB_RAW_LEN]) {
    uint8_t buf65[65];
    buf65[0] = 0x04u;
    memcpy(buf65 + 1, pub_raw, ICCOA_P256_PUB_RAW_LEN);
    if (mbedtls_ecp_group_load(grp, MBEDTLS_ECP_DP_SECP256R1) != 0) {
        return ICCOA_ERR_CRYPTO;
    }
    if (mbedtls_ecp_point_read_binary(grp, Q, buf65, sizeof(buf65)) != 0) {
        return ICCOA_ERR_CRYPTO;
    }
    if (mbedtls_ecp_check_pubkey(grp, Q) != 0) {
        return ICCOA_ERR_CRYPTO;
    }
    return ICCOA_OK;
}

int iccoa_crypto_p256_validate_pub(const uint8_t pub_raw[ICCOA_P256_PUB_RAW_LEN]) {
    if (!pub_raw) {
        return ICCOA_ERR_INVAL;
    }
    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    int rc = load_raw_pub_point(&grp, &Q, pub_raw);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

int iccoa_crypto_ecdsa_sign(iccoa_crypto_ctx_t *ctx,
                            const iccoa_p256_keypair_t *signer,
                            const uint8_t *msg, size_t msg_len,
                            uint8_t *sig_der, size_t sig_cap, size_t *sig_len) {
    if (!ctx || !ctx->rng || !signer || !signer->has_priv ||
        (!msg && msg_len > 0) || !sig_der || !sig_len) {
        return ICCOA_ERR_INVAL;
    }
    uint8_t hash[ICCOA_SHA256_LEN];
    int rc = iccoa_crypto_sha256(msg, msg_len, hash);
    if (rc != ICCOA_OK) {
        return rc;
    }

    mbedtls_ecdsa_context ecdsa;
    mbedtls_ecdsa_init(&ecdsa);
    rc = ICCOA_ERR_CRYPTO;
    if (mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, &ecdsa,
                             signer->priv, ICCOA_P256_PRIV_LEN) == 0) {
        size_t slen = 0;
        int mrc = mbedtls_ecdsa_write_signature(&ecdsa, MBEDTLS_MD_SHA256,
                                                hash, sizeof(hash),
                                                sig_der, sig_cap, &slen,
                                                mbedtls_ctr_drbg_random, &ctx->rng->drbg);
        if (mrc == 0) {
            *sig_len = slen;
            rc = ICCOA_OK;
        }
    }
    mbedtls_ecdsa_free(&ecdsa);
    return rc;
}

int iccoa_crypto_ecdsa_verify(const uint8_t pub_raw[ICCOA_P256_PUB_RAW_LEN],
                              const uint8_t *msg, size_t msg_len,
                              const uint8_t *sig_der, size_t sig_len) {
    if (!pub_raw || (!msg && msg_len > 0) || !sig_der || sig_len == 0) {
        return ICCOA_ERR_INVAL;
    }
    uint8_t hash[ICCOA_SHA256_LEN];
    int rc = iccoa_crypto_sha256(msg, msg_len, hash);
    if (rc != ICCOA_OK) {
        return rc;
    }

    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_ecdsa_context ecdsa;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecdsa_init(&ecdsa);

    rc = load_raw_pub_point(&grp, &Q, pub_raw);
    if (rc == ICCOA_OK) {
        if (mbedtls_ecp_set_public_key(MBEDTLS_ECP_DP_SECP256R1, &ecdsa, &Q) == 0 &&
            mbedtls_ecdsa_read_signature(&ecdsa, hash, sizeof(hash), sig_der, sig_len) == 0) {
            rc = ICCOA_OK;
        } else {
            rc = ICCOA_ERR_CRYPTO;
        }
    }

    mbedtls_ecdsa_free(&ecdsa);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

int iccoa_crypto_ecdh_shared(iccoa_crypto_ctx_t *ctx,
                             const iccoa_p256_keypair_t *local_eph,
                             const uint8_t peer_eph_pub[ICCOA_P256_PUB_RAW_LEN],
                             uint8_t out_secret[ICCOA_P256_SHARED_LEN]) {
    if (!ctx || !ctx->rng || !local_eph || !local_eph->has_priv ||
        !peer_eph_pub || !out_secret) {
        return ICCOA_ERR_INVAL;
    }
    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_mpi d, z;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);

    int rc = load_raw_pub_point(&grp, &Q, peer_eph_pub);
    if (rc == ICCOA_OK) {
        if (mbedtls_mpi_read_binary(&d, local_eph->priv, ICCOA_P256_PRIV_LEN) == 0 &&
            mbedtls_ecp_check_privkey(&grp, &d) == 0 &&
            mbedtls_ecdh_compute_shared(&grp, &z, &Q, &d,
                                        mbedtls_ctr_drbg_random, &ctx->rng->drbg) == 0 &&
            mbedtls_mpi_write_binary(&z, out_secret, ICCOA_P256_SHARED_LEN) == 0) {
            rc = ICCOA_OK;
        } else {
            rc = ICCOA_ERR_CRYPTO;
        }
    }

    mbedtls_mpi_free(&z);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

int iccoa_crypto_derive_session_key(const uint8_t shared_secret[ICCOA_P256_SHARED_LEN],
                                    const uint8_t client_nonce[ICCOA_NONCE_LEN],
                                    const uint8_t server_nonce[ICCOA_NONCE_LEN],
                                    uint8_t out_key[ICCOA_SESSION_KEY_LEN]) {
    if (!shared_secret || !client_nonce || !server_nonce || !out_key) {
        return ICCOA_ERR_INVAL;
    }
    uint8_t salt[ICCOA_SHA256_LEN];
    int rc = iccoa_crypto_sha256_concat2(client_nonce, ICCOA_NONCE_LEN,
                                         server_nonce, ICCOA_NONCE_LEN,
                                         salt);
    if (rc != ICCOA_OK) {
        return rc;
    }
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) {
        return ICCOA_ERR_CRYPTO;
    }
    static const unsigned char k_info[] = "session_key";
    int mrc = mbedtls_hkdf(md, salt, sizeof(salt),
                           shared_secret, ICCOA_P256_SHARED_LEN,
                           k_info, sizeof(k_info) - 1u,
                           out_key, ICCOA_SESSION_KEY_LEN);
    mbedtls_platform_zeroize(salt, sizeof(salt));
    return (mrc == 0) ? ICCOA_OK : ICCOA_ERR_CRYPTO;
}

/* ============================================================================
 * 3. AES-128-GCM Framed Payload & Full UCar Message Encryption / Decryption
 * ============================================================================ */

int iccoa_gcm_encrypt_payload_with_iv(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                                      const uint8_t *iv, size_t iv_len,
                                      const uint8_t *pt, size_t pt_len,
                                      uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!session_key || !out_len || (!pt && pt_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    /* Audited rule (SecurityManager.java:75): 0-byte body passes through unencrypted! */
    if (pt_len == 0) {
        *out_len = 0;
        return ICCOA_OK;
    }
    if (!iv || iv_len == 0 || iv_len > 64u || !out) {
        return ICCOA_ERR_INVAL;
    }
    size_t overhead = 4u + iv_len + 4u + ICCOA_GCM_TAG_LEN;
    if (pt_len > SIZE_MAX - overhead || pt_len + overhead > out_cap) {
        return ICCOA_ERR_OVERFLOW;
    }

    uint8_t *p = out;
    iccoa_wr_be32(p, (uint32_t)iv_len);
    p += 4u;
    memcpy(p, iv, iv_len);
    p += iv_len;
    iccoa_wr_be32(p, (uint32_t)(pt_len + ICCOA_GCM_TAG_LEN));
    p += 4u;
    uint8_t *ct_dst = p;
    uint8_t *tag_dst = p + pt_len;

    gcm_enc_lock();
    int rc = gcm_slot_prepare_locked(&g_enc_gcm_cache, session_key);
    if (rc == ICCOA_OK) {
        if (mbedtls_gcm_crypt_and_tag(&g_enc_gcm_cache.gcm, MBEDTLS_GCM_ENCRYPT,
                                      pt_len, iv, iv_len,
                                      NULL, 0,
                                      pt, ct_dst,
                                      ICCOA_GCM_TAG_LEN, tag_dst) == 0) {
            *out_len = pt_len + overhead;
            rc = ICCOA_OK;
        } else {
            rc = ICCOA_ERR_CRYPTO;
        }
    }
    gcm_enc_unlock();
    return rc;
}

int iccoa_gcm_encrypt_payload(iccoa_crypto_ctx_t *ctx,
                              const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                              const uint8_t *pt, size_t pt_len,
                              uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!ctx || !session_key || !out_len || (!pt && pt_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    if (pt_len == 0) {
        *out_len = 0;
        return ICCOA_OK;
    }
    uint8_t iv[ICCOA_GCM_IV_LEN];
    int rc = iccoa_crypto_random(ctx, iv, sizeof(iv));
    if (rc != ICCOA_OK) {
        return rc;
    }
    return iccoa_gcm_encrypt_payload_with_iv(session_key, iv, sizeof(iv),
                                             pt, pt_len, out, out_cap, out_len);
}

int iccoa_gcm_decrypt_payload(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                              const uint8_t *in, size_t in_len,
                              uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!session_key || !out_len || (!in && in_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    /* Audited rule (SecurityManager.java:142): 0-byte body passes through unencrypted! */
    if (in_len == 0) {
        *out_len = 0;
        return ICCOA_OK;
    }
    if (!out && out_cap > 0) {
        return ICCOA_ERR_INVAL;
    }

    gcm_dec_lock();
    int rc = gcm_slot_prepare_locked(&g_dec_gcm_cache, session_key);
    if (rc != ICCOA_OK) {
        gcm_dec_unlock();
        *out_len = 0;
        return rc;
    }

    size_t pos = 0;
    size_t total_pt = 0;

    while (pos < in_len) {
        if (4u > in_len - pos) {
            rc = ICCOA_ERR_PROTO;
            break;
        }
        uint32_t iv_len = iccoa_rd_be32(in + pos);
        pos += 4u;
        if (iv_len == 0 || iv_len > 64u || (size_t)iv_len > in_len - pos) {
            rc = ICCOA_ERR_PROTO;
            break;
        }
        const uint8_t *iv = in + pos;
        pos += iv_len;

        if (4u > in_len - pos) {
            rc = ICCOA_ERR_PROTO;
            break;
        }
        uint32_t enc_len = iccoa_rd_be32(in + pos);
        pos += 4u;
        if (enc_len < ICCOA_GCM_TAG_LEN || (size_t)enc_len > in_len - pos) {
            rc = ICCOA_ERR_PROTO;
            break;
        }
        size_t ct_len = (size_t)enc_len - ICCOA_GCM_TAG_LEN;
        const uint8_t *ct = in + pos;
        const uint8_t *tag = ct + ct_len;
        pos += enc_len;

        if (ct_len > out_cap - total_pt) {
            rc = ICCOA_ERR_OVERFLOW;
            break;
        }
        static const uint8_t k_empty = 0;
        uint8_t dummy_out = 0;
        int mrc = mbedtls_gcm_auth_decrypt(&g_dec_gcm_cache.gcm, ct_len,
                                           iv, iv_len,
                                           NULL, 0,
                                           tag, ICCOA_GCM_TAG_LEN,
                                           ct_len > 0 ? ct : &k_empty,
                                           ct_len > 0 ? (out + total_pt) : &dummy_out);
        if (mrc != 0) {
            rc = ICCOA_ERR_CRYPTO;
            break;
        }
        total_pt += ct_len;
    }

    gcm_dec_unlock();
    if (rc != ICCOA_OK) {
        if (out && total_pt > 0) {
            mbedtls_platform_zeroize(out, total_pt);
        }
        *out_len = 0;
        return rc;
    }
    *out_len = total_pt;
    return ICCOA_OK;
}

int iccoa_ucar_encrypt_message(iccoa_crypto_ctx_t *ctx,
                               const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                               const uint8_t *plain_msg, size_t plain_len,
                               uint8_t *out_msg, size_t out_cap, size_t *out_len) {
    if (!ctx || !session_key || !plain_msg || !out_msg || !out_len ||
        plain_len < ICCOA_UCAR_HEADER_SIZE) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_ucar_header_t hdr;
    int rc = iccoa_ucar_unpack_header(plain_msg, &hdr);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (hdr.total_len != plain_len) {
        return ICCOA_ERR_PROTO;
    }
    size_t body_len = plain_len - ICCOA_UCAR_HEADER_SIZE;
    if (body_len == 0) {
        if (out_cap < ICCOA_UCAR_HEADER_SIZE) {
            return ICCOA_ERR_OVERFLOW;
        }
        memcpy(out_msg, plain_msg, ICCOA_UCAR_HEADER_SIZE);
        *out_len = ICCOA_UCAR_HEADER_SIZE;
        return ICCOA_OK;
    }
    if (out_cap < ICCOA_UCAR_HEADER_SIZE) {
        return ICCOA_ERR_OVERFLOW;
    }
    size_t enc_body_len = 0;
    rc = iccoa_gcm_encrypt_payload(ctx, session_key,
                                   plain_msg + ICCOA_UCAR_HEADER_SIZE, body_len,
                                   out_msg + ICCOA_UCAR_HEADER_SIZE,
                                   out_cap - ICCOA_UCAR_HEADER_SIZE, &enc_body_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    memcpy(out_msg, plain_msg, ICCOA_UCAR_HEADER_SIZE);
    size_t new_total = ICCOA_UCAR_HEADER_SIZE + enc_body_len;
    rc = iccoa_ucar_update_header_len(out_msg, (uint32_t)new_total);
    if (rc != ICCOA_OK) {
        return rc;
    }
    *out_len = new_total;
    return ICCOA_OK;
}

int iccoa_ucar_decrypt_message(const uint8_t session_key[ICCOA_SESSION_KEY_LEN],
                               const uint8_t *enc_msg, size_t enc_len,
                               uint8_t *out_msg, size_t out_cap, size_t *out_len) {
    if (!session_key || !enc_msg || !out_msg || !out_len ||
        enc_len < ICCOA_UCAR_HEADER_SIZE) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_ucar_header_t hdr;
    int rc = iccoa_ucar_unpack_header(enc_msg, &hdr);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (hdr.total_len != enc_len) {
        return ICCOA_ERR_PROTO;
    }
    size_t body_len = enc_len - ICCOA_UCAR_HEADER_SIZE;
    if (body_len == 0) {
        if (out_cap < ICCOA_UCAR_HEADER_SIZE) {
            return ICCOA_ERR_OVERFLOW;
        }
        memcpy(out_msg, enc_msg, ICCOA_UCAR_HEADER_SIZE);
        *out_len = ICCOA_UCAR_HEADER_SIZE;
        return ICCOA_OK;
    }
    if (out_cap < ICCOA_UCAR_HEADER_SIZE) {
        return ICCOA_ERR_OVERFLOW;
    }
    size_t pt_body_len = 0;
    rc = iccoa_gcm_decrypt_payload(session_key,
                                   enc_msg + ICCOA_UCAR_HEADER_SIZE, body_len,
                                   out_msg + ICCOA_UCAR_HEADER_SIZE,
                                   out_cap - ICCOA_UCAR_HEADER_SIZE, &pt_body_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    memcpy(out_msg, enc_msg, ICCOA_UCAR_HEADER_SIZE);
    size_t new_total = ICCOA_UCAR_HEADER_SIZE + pt_body_len;
    rc = iccoa_ucar_update_header_len(out_msg, (uint32_t)new_total);
    if (rc != ICCOA_OK) {
        return rc;
    }
    *out_len = new_total;
    return ICCOA_OK;
}

/* ============================================================================
 * 4. Persistent Identity & Multi-Device Peer Store
 * ============================================================================ */

int iccoa_crypto_generate_safe_car_id(iccoa_crypto_ctx_t *ctx, uint8_t out_car_id[6]) {
    if (!ctx || !out_car_id) {
        return ICCOA_ERR_INVAL;
    }
    char pin[9];
    for (int attempt = 0; attempt < 64; attempt++) {
        int rc = iccoa_crypto_random(ctx, out_car_id, 6);
        if (rc != ICCOA_OK) {
            return rc;
        }
        iccoa_crypto_calc_usb_pin(out_car_id, pin);
        if (iccoa_usb_pin_is_alnum(pin)) {
            return ICCOA_OK;
        }
    }
    /* Deterministic clamping fallback if 64 random draws all hit '+'/'/' (p < 1e-40):
     * clamp any 6-bit Base64 sextet >= 62 down into [0..61] ([A-Za-z0-9]). */
    for (int g = 0; g < 2; g++) {
        uint32_t v = ((uint32_t)out_car_id[g * 3 + 0] << 16) |
                     ((uint32_t)out_car_id[g * 3 + 1] << 8)  |
                     ((uint32_t)out_car_id[g * 3 + 2]);
        uint32_t s0 = (v >> 18) & 0x3Fu; if (s0 >= 62u) s0 -= 2u;
        uint32_t s1 = (v >> 12) & 0x3Fu; if (s1 >= 62u) s1 -= 2u;
        uint32_t s2 = (v >> 6)  & 0x3Fu; if (s2 >= 62u) s2 -= 2u;
        uint32_t s3 = v & 0x3Fu;         if (s3 >= 62u) s3 -= 2u;
        uint32_t nv = (s0 << 18) | (s1 << 12) | (s2 << 6) | s3;
        out_car_id[g * 3 + 0] = (uint8_t)((nv >> 16) & 0xFFu);
        out_car_id[g * 3 + 1] = (uint8_t)((nv >> 8)  & 0xFFu);
        out_car_id[g * 3 + 2] = (uint8_t)(nv & 0xFFu);
    }
    return ICCOA_OK;
}

static int load_or_create_car_id(iccoa_crypto_ctx_t *ctx) {
    char path[320];
    bool has_dir = (ctx->persist_dir[0] != '\0');
    if (has_dir && build_path(path, sizeof(path), ctx->persist_dir, "car_id.bin") == ICCOA_OK) {
        uint8_t buf[32];
        size_t n = 0;
        if (read_entire_file(path, buf, sizeof(buf), &n) == ICCOA_OK) {
            if (n == CAR_ID_FILE_SIZE &&
                memcmp(buf, CAR_ID_MAGIC, 4) == 0 &&
                iccoa_rd_le32(buf + 4) == PERSIST_VER) {
                uint16_t stored = iccoa_rd_le16(buf + 14);
                uint16_t actual = iccoa_crc16_arc(buf, 14);
                if (stored == actual) {
                    memcpy(ctx->car_id_bytes, buf + 8, 6);
                    return ICCOA_OK;
                }
            } else if (n == 6u) {
                memcpy(ctx->car_id_bytes, buf, 6);
                return ICCOA_OK;
            }
            ICCOA_LOGW(TAG, "car_id.bin invalid/corrupt, regenerating");
        }
    }

    int rc = iccoa_crypto_generate_safe_car_id(ctx, ctx->car_id_bytes);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (has_dir) {
        (void)ensure_dir_exists(ctx->persist_dir);
        if (build_path(path, sizeof(path), ctx->persist_dir, "car_id.bin") == ICCOA_OK) {
            uint8_t out[CAR_ID_FILE_SIZE];
            memcpy(out + 0, CAR_ID_MAGIC, 4);
            iccoa_wr_le32(out + 4, PERSIST_VER);
            memcpy(out + 8, ctx->car_id_bytes, 6);
            iccoa_wr_le16(out + 14, iccoa_crc16_arc(out, 14));
            if (write_entire_file(path, out, sizeof(out)) != ICCOA_OK) {
                ICCOA_LOGW(TAG, "Failed to persist car_id.bin at %s", path);
            }
        }
    }
    return ICCOA_OK;
}

static int load_or_create_car_key(iccoa_crypto_ctx_t *ctx) {
    char path[320];
    bool has_dir = (ctx->persist_dir[0] != '\0');
    if (has_dir && build_path(path, sizeof(path), ctx->persist_dir, "car_key.bin") == ICCOA_OK) {
        uint8_t buf[128];
        size_t n = 0;
        if (read_entire_file(path, buf, sizeof(buf), &n) == ICCOA_OK &&
            n == CAR_KEY_FILE_SIZE &&
            memcmp(buf, CAR_KEY_MAGIC, 4) == 0 &&
            iccoa_rd_le32(buf + 4) == PERSIST_VER) {
            uint16_t stored = iccoa_rd_le16(buf + 104);
            uint16_t actual = iccoa_crc16_arc(buf, 104);
            if (stored == actual) {
                iccoa_p256_keypair_t kp;
                if (iccoa_crypto_p256_from_priv(ctx, buf + 8, &kp) == ICCOA_OK &&
                    memcmp(kp.pub, buf + 40, ICCOA_P256_PUB_RAW_LEN) == 0) {
                    ctx->car_auth_key = kp;
                    mbedtls_platform_zeroize(buf, sizeof(buf));
                    return ICCOA_OK;
                }
                mbedtls_platform_zeroize(&kp, sizeof(kp));
            }
            ICCOA_LOGW(TAG, "car_key.bin invalid/corrupt, regenerating");
        }
        mbedtls_platform_zeroize(buf, sizeof(buf));
    }

    int rc = iccoa_crypto_p256_gen_keypair(ctx, &ctx->car_auth_key);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (has_dir) {
        (void)ensure_dir_exists(ctx->persist_dir);
        if (build_path(path, sizeof(path), ctx->persist_dir, "car_key.bin") == ICCOA_OK) {
            uint8_t out[CAR_KEY_FILE_SIZE];
            memcpy(out + 0, CAR_KEY_MAGIC, 4);
            iccoa_wr_le32(out + 4, PERSIST_VER);
            memcpy(out + 8, ctx->car_auth_key.priv, ICCOA_P256_PRIV_LEN);
            memcpy(out + 40, ctx->car_auth_key.pub, ICCOA_P256_PUB_RAW_LEN);
            iccoa_wr_le16(out + 104, iccoa_crc16_arc(out, 104));
            int wrc = write_entire_file(path, out, sizeof(out));
            mbedtls_platform_zeroize(out, sizeof(out));
            if (wrc != ICCOA_OK) {
                ICCOA_LOGW(TAG, "Failed to persist car_key.bin at %s", path);
            }
        }
    }
    return ICCOA_OK;
}

int iccoa_crypto_load_peers(iccoa_crypto_ctx_t *ctx) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    ctx->peer_count = 0;
    ctx->last_peer_idx = -1;
    if (ctx->persist_dir[0] == '\0') {
        return ICCOA_OK;
    }

    char path[320];
    int rc = build_path(path, sizeof(path), ctx->persist_dir, "peers.bin");
    if (rc != ICCOA_OK) {
        return rc;
    }

    const size_t max_file = PEERS_HDR_SIZE + ICCOA_MAX_PEERS * PEER_REC_WIRE_SIZE;
    uint8_t *buf = (uint8_t *)malloc(max_file);
    if (!buf) {
        return ICCOA_ERR_NOMEM;
    }
    size_t n = 0;
    rc = read_entire_file(path, buf, max_file, &n);
    if (rc == ICCOA_ERR_NOT_FOUND) {
        free(buf);
        return ICCOA_OK;
    }
    if (rc != ICCOA_OK || n < PEERS_HDR_SIZE ||
        memcmp(buf, PEERS_MAGIC, 4) != 0 ||
        iccoa_rd_le32(buf + 4) != PERSIST_VER) {
        free(buf);
        return ICCOA_ERR_PROTO;
    }

    uint32_t count = iccoa_rd_le32(buf + 8);
    int32_t last_idx = (int32_t)iccoa_rd_le32(buf + 12);
    uint16_t stored_crc = iccoa_rd_le16(buf + 16);
    if (count > ICCOA_MAX_PEERS || n != PEERS_HDR_SIZE + (size_t)count * PEER_REC_WIRE_SIZE) {
        free(buf);
        return ICCOA_ERR_PROTO;
    }

    /* Compute CRC over header[0..15] followed by records[18..n] */
    uint8_t saved_crc[2] = { buf[16], buf[17] };
    buf[16] = 0;
    buf[17] = 0;
    uint16_t actual_crc = iccoa_crc16_arc(buf, n);
    buf[16] = saved_crc[0];
    buf[17] = saved_crc[1];
    if (stored_crc != actual_crc) {
        free(buf);
        return ICCOA_ERR_CRC;
    }

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *rec = buf + PEERS_HDR_SIZE + (size_t)i * PEER_REC_WIRE_SIZE;
        iccoa_peer_record_t *dst = &ctx->peers[i];
        memset(dst, 0, sizeof(*dst));
        uint32_t id_len = iccoa_rd_le32(rec + 0);
        if (id_len > ICCOA_PEER_ID_MAX_LEN) {
            id_len = ICCOA_PEER_ID_MAX_LEN;
        }
        dst->device_id_len = id_len;
        memcpy(dst->device_id, rec + 4, id_len);
        memcpy(dst->auth_pk, rec + 132, ICCOA_P256_PUB_RAW_LEN);
        memcpy(dst->model, rec + 196, sizeof(dst->model));
        dst->model[sizeof(dst->model) - 1] = '\0';
        dst->last_seen_sec = iccoa_rd_le64(rec + 260);
    }
    ctx->peer_count = count;
    ctx->last_peer_idx = (last_idx >= 0 && (uint32_t)last_idx < count) ? last_idx : -1;
    ctx->peers_gen++;
    free(buf);
    return ICCOA_OK;
}

int iccoa_crypto_save_peers(const iccoa_crypto_ctx_t *ctx) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    if (ctx->persist_dir[0] == '\0') {
        return ICCOA_OK;
    }
    (void)ensure_dir_exists(ctx->persist_dir);
    char path[320];
    int rc = build_path(path, sizeof(path), ctx->persist_dir, "peers.bin");
    if (rc != ICCOA_OK) {
        return rc;
    }

    size_t total = PEERS_HDR_SIZE + ctx->peer_count * PEER_REC_WIRE_SIZE;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf) {
        return ICCOA_ERR_NOMEM;
    }
    memcpy(buf + 0, PEERS_MAGIC, 4);
    iccoa_wr_le32(buf + 4, PERSIST_VER);
    iccoa_wr_le32(buf + 8, (uint32_t)ctx->peer_count);
    iccoa_wr_le32(buf + 12, (uint32_t)ctx->last_peer_idx);
    buf[16] = 0;
    buf[17] = 0;

    for (size_t i = 0; i < ctx->peer_count; i++) {
        uint8_t *rec = buf + PEERS_HDR_SIZE + i * PEER_REC_WIRE_SIZE;
        const iccoa_peer_record_t *src = &ctx->peers[i];
        iccoa_wr_le32(rec + 0, (uint32_t)src->device_id_len);
        memcpy(rec + 4, src->device_id, src->device_id_len);
        memcpy(rec + 132, src->auth_pk, ICCOA_P256_PUB_RAW_LEN);
        memcpy(rec + 196, src->model, sizeof(src->model));
        iccoa_wr_le64(rec + 260, src->last_seen_sec);
    }
    uint16_t crc = iccoa_crc16_arc(buf, total);
    iccoa_wr_le16(buf + 16, crc);

    rc = write_entire_file(path, buf, total);
    free(buf);
    return rc;
}

int iccoa_crypto_load_or_create_identity(iccoa_crypto_ctx_t *ctx, iccoa_config_t *cfg) {
    if (!ctx) {
        return ICCOA_ERR_INVAL;
    }
    if (cfg && cfg->persist_dir[0] != '\0' && ctx->persist_dir[0] == '\0') {
        snprintf(ctx->persist_dir, sizeof(ctx->persist_dir), "%s", cfg->persist_dir);
    }
    int rc = load_or_create_car_id(ctx);
    if (rc != ICCOA_OK) {
        return rc;
    }
    rc = load_or_create_car_key(ctx);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (iccoa_crypto_load_peers(ctx) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "peers.bin unreadable/corrupt, starting with empty peer table");
        ctx->peer_count = 0;
        ctx->last_peer_idx = -1;
    }
    if (cfg) {
        iccoa_config_set_car_id(cfg, ctx->car_id_bytes);
    }
    return ICCOA_OK;
}

int iccoa_crypto_find_peer(const iccoa_crypto_ctx_t *ctx,
                           const uint8_t *device_id, size_t device_id_len,
                           iccoa_peer_record_t *out_rec, int32_t *out_idx) {
    if (!ctx || !device_id || device_id_len == 0) {
        return ICCOA_ERR_INVAL;
    }
    for (size_t i = 0; i < ctx->peer_count; i++) {
        if (ctx->peers[i].device_id_len == device_id_len &&
            memcmp(ctx->peers[i].device_id, device_id, device_id_len) == 0) {
            if (out_rec) *out_rec = ctx->peers[i];
            if (out_idx) *out_idx = (int32_t)i;
            return ICCOA_OK;
        }
    }
    return ICCOA_ERR_NOT_FOUND;
}

int iccoa_crypto_save_peer(iccoa_crypto_ctx_t *ctx,
                           const uint8_t *device_id, size_t device_id_len,
                           const uint8_t auth_pk[ICCOA_P256_PUB_RAW_LEN],
                           const char *model) {
    if (!ctx || !device_id || device_id_len == 0 || device_id_len > ICCOA_PEER_ID_MAX_LEN || !auth_pk) {
        return ICCOA_ERR_INVAL;
    }
    int32_t idx = -1;
    if (iccoa_crypto_find_peer(ctx, device_id, device_id_len, NULL, &idx) != ICCOA_OK) {
        if (ctx->peer_count < ICCOA_MAX_PEERS) {
            idx = (int32_t)ctx->peer_count++;
        } else {
            /* Evict least-recently-seen peer */
            idx = 0;
            for (size_t i = 1; i < ctx->peer_count; i++) {
                if (ctx->peers[i].last_seen_sec < ctx->peers[idx].last_seen_sec) {
                    idx = (int32_t)i;
                }
            }
        }
    }
    iccoa_peer_record_t *rec = &ctx->peers[idx];
    memset(rec, 0, sizeof(*rec));
    memcpy(rec->device_id, device_id, device_id_len);
    rec->device_id_len = device_id_len;
    memcpy(rec->auth_pk, auth_pk, ICCOA_P256_PUB_RAW_LEN);
    if (model && model[0] != '\0') {
        snprintf(rec->model, sizeof(rec->model), "%s", model);
    }
    rec->last_seen_sec = (uint64_t)iccoa_time_sec();
    ctx->last_peer_idx = idx;
    ctx->peers_gen++;
    return iccoa_crypto_save_peers(ctx);
}

int iccoa_crypto_delete_peer(iccoa_crypto_ctx_t *ctx,
                             const uint8_t *device_id, size_t device_id_len) {
    if (!ctx || !device_id || device_id_len == 0) {
        return ICCOA_ERR_INVAL;
    }
    int32_t idx = -1;
    int rc = iccoa_crypto_find_peer(ctx, device_id, device_id_len, NULL, &idx);
    if (rc != ICCOA_OK) {
        return rc;
    }
    for (size_t i = (size_t)idx; i + 1 < ctx->peer_count; i++) {
        ctx->peers[i] = ctx->peers[i + 1];
    }
    ctx->peer_count--;
    mbedtls_platform_zeroize(&ctx->peers[ctx->peer_count], sizeof(iccoa_peer_record_t));
    if (ctx->last_peer_idx == idx) {
        ctx->last_peer_idx = (ctx->peer_count > 0) ? 0 : -1;
    } else if (ctx->last_peer_idx > idx) {
        ctx->last_peer_idx--;
    }
    ctx->peers_gen++;
    return iccoa_crypto_save_peers(ctx);
}

size_t iccoa_crypto_list_peer_ids(const iccoa_crypto_ctx_t *ctx,
                                  char out_ids[][64],
                                  size_t max_ids) {
    if (!ctx || !out_ids || max_ids == 0u) {
        return 0u;
    }
    size_t limit = ICCOA_MIN(max_ids, (size_t)ICCOA_MAX_PEERS);
    size_t written = 0u;
    for (size_t i = 0u; i < ctx->peer_count && written < limit; i++) {
        const iccoa_peer_record_t *rec = &ctx->peers[i];
        if (rec->device_id_len == 0u) {
            continue;
        }
        size_t copy_len = ICCOA_MIN(rec->device_id_len, 63u);
        size_t actual_len = 0u;
        while (actual_len < copy_len && rec->device_id[actual_len] != '\0') {
            actual_len++;
        }
        if (actual_len == 0u) {
            continue;
        }
        char cand[64];
        memcpy(cand, rec->device_id, actual_len);
        cand[actual_len] = '\0';

        bool dup = false;
        for (size_t j = 0u; j < written; j++) {
            if (strcmp(out_ids[j], cand) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            memcpy(out_ids[written], cand, actual_len + 1u);
            written++;
        }
    }
    return written;
}

uint64_t iccoa_crypto_get_peers_gen(const iccoa_crypto_ctx_t *ctx) {
    return ctx ? ctx->peers_gen : 0u;
}

/* ============================================================================
 * 5. High-Level Server (Car) AUTH Handshake State Machine
 * ============================================================================ */

int iccoa_auth_session_init(iccoa_auth_session_t *sess,
                            iccoa_crypto_ctx_t *crypto,
                            const iccoa_config_t *cfg) {
    if (!sess || !crypto || !cfg) {
        return ICCOA_ERR_INVAL;
    }
    memset(sess, 0, sizeof(*sess));
    sess->crypto = crypto;
    sess->cfg = *cfg;
    return ICCOA_OK;
}

void iccoa_auth_session_reset(iccoa_auth_session_t *sess) {
    if (!sess) {
        return;
    }
    mbedtls_platform_zeroize(sess->session_key, sizeof(sess->session_key));
    sess->has_session_key = false;
    sess->confirmed = false;
    sess->was_quick_reconnect = false;
    sess->negotiated_work_modes = 0;
    sess->peer_id_len = 0;
    sess->peer_model[0] = '\0';
    sess->connection_info[0] = '\0';
}

void iccoa_auth_session_set_pin(iccoa_auth_session_t *sess, const char *pin) {
    if (!sess) return;
    if (pin && pin[0] != '\0') {
        snprintf(sess->pin_override, sizeof(sess->pin_override), "%s", pin);
    } else {
        sess->pin_override[0] = '\0';
    }
}

void iccoa_auth_session_set_alt_pin(iccoa_auth_session_t *sess, const char *alt_pin) {
    if (!sess) return;
    if (alt_pin && alt_pin[0] != '\0') {
        snprintf(sess->alt_pin_override, sizeof(sess->alt_pin_override), "%s", alt_pin);
    } else {
        sess->alt_pin_override[0] = '\0';
    }
}

static int pack_auth_response_packet(const iccoa_ucar_header_t *req_hdr,
                                     const iccoa_pb_auth_response_t *resp,
                                     uint8_t *out_pkt, size_t out_cap, size_t *out_len) {
    uint8_t pb_buf[512];
    size_t pb_len = 0;
    int rc = iccoa_pb_encode_auth_response(resp, pb_buf, sizeof(pb_buf), &pb_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    iccoa_ucar_header_t h;
    memset(&h, 0, sizeof(h));
    h.seq         = req_hdr ? req_hdr->seq : 0;
    h.timestamp   = iccoa_time_sec();
    h.source      = ICCOA_SRC_CAR;
    h.data_format = ICCOA_FMT_PB3;
    h.msg_type    = ICCOA_MSG_RES;
    h.category    = ICCOA_CAT_AUTH;
    h.method      = ICCOA_AUTH_METHOD_RESPONSE;
    h.reserved    = req_hdr ? req_hdr->reserved : 0;
    return iccoa_ucar_build_packet(out_pkt, out_cap, &h, pb_buf, pb_len, out_len);
}

static void fill_auth_response_v15_meta(iccoa_pb_auth_response_t *resp,
                                        const iccoa_config_t *cfg,
                                        int32_t selected_work_mode,
                                        int32_t result) {
    resp->version               = ICCOA_PROTO_VER_1_5;
    resp->result                = result;
    resp->has_work_modes        = true;
    resp->work_modes            = selected_work_mode;
    resp->has_day_or_night_mode = true;
    resp->day_or_night_mode     = (int32_t)cfg->day_night_mode;
    resp->has_screen_info       = true;
    (void)iccoa_config_format_screen_info(cfg, resp->screen_info, sizeof(resp->screen_info));
}

int iccoa_auth_handle_request(iccoa_auth_session_t *sess,
                              const iccoa_ucar_header_t *req_hdr,
                              const uint8_t *req_body, size_t req_body_len,
                              uint8_t *resp_pkt, size_t resp_cap, size_t *resp_len) {
    if (!sess || !sess->crypto || !req_hdr || !resp_pkt || !resp_len ||
        (!req_body && req_body_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    *resp_len = 0;

    /* Ensure car identity key is ready */
    if (!sess->crypto->car_auth_key.has_priv || !sess->crypto->car_auth_key.has_pub) {
        int irc = iccoa_crypto_load_or_create_identity(sess->crypto, &sess->cfg);
        if (irc != ICCOA_OK) {
            return irc;
        }
    }

    iccoa_pb_auth_request_t req;
    int rc = iccoa_pb_decode_auth_request(req_body, req_body_len, &req);
    if (rc != ICCOA_OK) {
        iccoa_pb_auth_response_t err_resp;
        memset(&err_resp, 0, sizeof(err_resp));
        fill_auth_response_v15_meta(&err_resp, &sess->cfg,
                                    (int32_t)sess->cfg.work_modes,
                                    ICCOA_AUTH_RES_INTERNAL_ERROR);
        (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
        return rc;
    }

    /* Negotiate workModes (always preserve NORMAL_CAST = 0x1 when intersecting) */
    int32_t selected_wm = (int32_t)sess->cfg.work_modes;
    if (req.has_work_modes && req.work_modes != 0) {
        int32_t common = (int32_t)((uint32_t)req.work_modes & sess->cfg.work_modes);
        selected_wm = (common != 0) ? common : (int32_t)ICCOA_WORK_MODE_NORMAL_CAST;
    }
    if (selected_wm == 0) {
        selected_wm = (int32_t)ICCOA_WORK_MODE_NORMAL_CAST;
    }

    if (req.random_len != ICCOA_NONCE_LEN ||
        req.id_len == 0 ||
        req.agreement_pk_len != ICCOA_P256_PUB_RAW_LEN ||
        req.agreement_pk_sig_len == 0) {
        iccoa_pb_auth_response_t err_resp;
        memset(&err_resp, 0, sizeof(err_resp));
        fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
        (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
        return ICCOA_ERR_PROTO;
    }

    const char *pin_str = (sess->pin_override[0] != '\0') ? sess->pin_override : sess->cfg.usb_pin;
    size_t pin_len = strlen(pin_str);
    if (pin_len < 6u) {
        iccoa_pb_auth_response_t err_resp;
        memset(&err_resp, 0, sizeof(err_resp));
        fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
        (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
        return ICCOA_ERR_INVAL;
    }

    bool normal_conn = (req.auth_pk_len > 0 && req.auth_pk_hmac_len > 0);
    uint8_t phone_auth_pk[ICCOA_P256_PUB_RAW_LEN];

    if (normal_conn) {
        if (req.auth_pk_len != ICCOA_P256_PUB_RAW_LEN || req.auth_pk_hmac_len != ICCOA_HMAC_LEN) {
            iccoa_pb_auth_response_t err_resp;
            memset(&err_resp, 0, sizeof(err_resp));
            fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
            (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
            return ICCOA_ERR_PROTO;
        }
        uint8_t expected_hmac[ICCOA_HMAC_LEN];
        rc = iccoa_crypto_pin_hmac((const uint8_t *)pin_str, pin_len,
                                   req.random, req.random_len,
                                   req.auth_pk, req.auth_pk_len,
                                   expected_hmac);
        bool hmac_ok = (rc == ICCOA_OK &&
                        iccoa_crypto_ct_equal(expected_hmac, req.auth_pk_hmac, ICCOA_HMAC_LEN));
        if (!hmac_ok && sess->alt_pin_override[0] != '\0') {
            size_t alt_len = strlen(sess->alt_pin_override);
            if (alt_len >= 6u) {
                uint8_t alt_hmac[ICCOA_HMAC_LEN];
                int arc = iccoa_crypto_pin_hmac((const uint8_t *)sess->alt_pin_override, alt_len,
                                                req.random, req.random_len,
                                                req.auth_pk, req.auth_pk_len,
                                                alt_hmac);
                if (arc == ICCOA_OK &&
                    iccoa_crypto_ct_equal(alt_hmac, req.auth_pk_hmac, ICCOA_HMAC_LEN)) {
                    hmac_ok = true;
                    ICCOA_LOGI(TAG, "AUTH PIN_HMAC matched secondary BLE push-PIN fallback");
                }
            }
        }
        if (!hmac_ok) {
            iccoa_pb_auth_response_t err_resp;
            memset(&err_resp, 0, sizeof(err_resp));
            fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
            (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
            return ICCOA_ERR_AUTH_PIN;
        }
        memcpy(phone_auth_pk, req.auth_pk, ICCOA_P256_PUB_RAW_LEN);
    } else {
        iccoa_peer_record_t saved;
        int32_t found_idx = -1;
        if (iccoa_crypto_find_peer(sess->crypto, req.id, req.id_len, &saved, &found_idx) != ICCOA_OK) {
            iccoa_pb_auth_response_t r1;
            memset(&r1, 0, sizeof(r1));
            fill_auth_response_v15_meta(&r1, &sess->cfg, selected_wm, ICCOA_AUTH_RES_NEED_NORMAL_PROCEDURE);
            (void)pack_auth_response_packet(req_hdr, &r1, resp_pkt, resp_cap, resp_len);
            return ICCOA_ERR_AUTH_NEED_NORMAL;
        }
        bool allow = (sess->crypto->last_peer_idx < 0) ||
                     (sess->crypto->last_peer_idx == found_idx) ||
                     req.user_confirmed ||
                     sess->cfg.allow_direct_connect;
        if (!allow) {
            iccoa_pb_auth_response_t r2;
            memset(&r2, 0, sizeof(r2));
            fill_auth_response_v15_meta(&r2, &sess->cfg, selected_wm, ICCOA_AUTH_RES_NEED_USER_CONFIRM);
            (void)pack_auth_response_packet(req_hdr, &r2, resp_pkt, resp_cap, resp_len);
            return ICCOA_ERR_AUTH_NEED_CONFIRM;
        }
        memcpy(phone_auth_pk, saved.auth_pk, ICCOA_P256_PUB_RAW_LEN);
    }

    /* Verify phone's ECDSA-SHA256 signature over (phone_agreement_pk || Na) */
    uint8_t phone_signed[ICCOA_P256_PUB_RAW_LEN + ICCOA_NONCE_LEN];
    memcpy(phone_signed, req.agreement_pk, ICCOA_P256_PUB_RAW_LEN);
    memcpy(phone_signed + ICCOA_P256_PUB_RAW_LEN, req.random, ICCOA_NONCE_LEN);
    rc = iccoa_crypto_ecdsa_verify(phone_auth_pk, phone_signed, sizeof(phone_signed),
                                   req.agreement_pk_sig, req.agreement_pk_sig_len);
    if (rc != ICCOA_OK) {
        iccoa_pb_auth_response_t err_resp;
        memset(&err_resp, 0, sizeof(err_resp));
        fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
        (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
        return ICCOA_ERR_CRYPTO;
    }

    /* Generate car ephemeral P-256 keypair and 32B server nonce Nb */
    iccoa_p256_keypair_t car_eph;
    uint8_t car_nonce[ICCOA_NONCE_LEN];
    uint8_t shared[ICCOA_P256_SHARED_LEN];
    uint8_t new_key[ICCOA_SESSION_KEY_LEN];

    rc = iccoa_crypto_p256_gen_keypair(sess->crypto, &car_eph);
    if (rc == ICCOA_OK) rc = iccoa_crypto_random(sess->crypto, car_nonce, sizeof(car_nonce));
    if (rc == ICCOA_OK) rc = iccoa_crypto_ecdh_shared(sess->crypto, &car_eph, req.agreement_pk, shared);
    if (rc == ICCOA_OK) rc = iccoa_crypto_derive_session_key(shared, req.random, car_nonce, new_key);
    mbedtls_platform_zeroize(shared, sizeof(shared));
    if (rc != ICCOA_OK) {
        mbedtls_platform_zeroize(&car_eph, sizeof(car_eph));
        iccoa_pb_auth_response_t err_resp;
        memset(&err_resp, 0, sizeof(err_resp));
        fill_auth_response_v15_meta(&err_resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_INTERNAL_ERROR);
        (void)pack_auth_response_packet(req_hdr, &err_resp, resp_pkt, resp_cap, resp_len);
        return rc;
    }

    /* Build car ECDSA-SHA256 signature over (car_eph_pk || phone_eph_pk || Nb || Na) */
    uint8_t car_signed[ICCOA_P256_PUB_RAW_LEN * 2 + ICCOA_NONCE_LEN * 2];
    memcpy(car_signed + 0,   car_eph.pub,      ICCOA_P256_PUB_RAW_LEN);
    memcpy(car_signed + 64,  req.agreement_pk, ICCOA_P256_PUB_RAW_LEN);
    memcpy(car_signed + 128, car_nonce,        ICCOA_NONCE_LEN);
    memcpy(car_signed + 160, req.random,       ICCOA_NONCE_LEN);

    iccoa_pb_auth_response_t resp;
    memset(&resp, 0, sizeof(resp));
    fill_auth_response_v15_meta(&resp, &sess->cfg, selected_wm, ICCOA_AUTH_RES_OK);

    memcpy(resp.agreement_pk, car_eph.pub, ICCOA_P256_PUB_RAW_LEN);
    resp.agreement_pk_len = ICCOA_P256_PUB_RAW_LEN;
    memcpy(resp.random, car_nonce, ICCOA_NONCE_LEN);
    resp.random_len = ICCOA_NONCE_LEN;

    rc = iccoa_crypto_ecdsa_sign(sess->crypto, &sess->crypto->car_auth_key,
                                 car_signed, sizeof(car_signed),
                                 resp.agreement_pk_sig, sizeof(resp.agreement_pk_sig),
                                 &resp.agreement_pk_sig_len);
    mbedtls_platform_zeroize(&car_eph, sizeof(car_eph));
    if (rc != ICCOA_OK) {
        mbedtls_platform_zeroize(new_key, sizeof(new_key));
        return rc;
    }

    if (normal_conn) {
        /* Include car_auth_pk & PIN_HMAC(pin, Nb || Na, car_auth_pk || phone_auth_pk) */
        memcpy(resp.auth_pk, sess->crypto->car_auth_key.pub, ICCOA_P256_PUB_RAW_LEN);
        resp.auth_pk_len = ICCOA_P256_PUB_RAW_LEN;

        uint8_t nonce_pair[ICCOA_NONCE_LEN * 2];
        memcpy(nonce_pair, car_nonce, ICCOA_NONCE_LEN);
        memcpy(nonce_pair + ICCOA_NONCE_LEN, req.random, ICCOA_NONCE_LEN);

        uint8_t pk_pair[ICCOA_P256_PUB_RAW_LEN * 2];
        memcpy(pk_pair, sess->crypto->car_auth_key.pub, ICCOA_P256_PUB_RAW_LEN);
        memcpy(pk_pair + ICCOA_P256_PUB_RAW_LEN, phone_auth_pk, ICCOA_P256_PUB_RAW_LEN);

        rc = iccoa_crypto_pin_hmac((const uint8_t *)pin_str, pin_len,
                                   nonce_pair, sizeof(nonce_pair),
                                   pk_pair, sizeof(pk_pair),
                                   resp.auth_pk_hmac);
        if (rc != ICCOA_OK) {
            mbedtls_platform_zeroize(new_key, sizeof(new_key));
            return rc;
        }
        resp.auth_pk_hmac_len = ICCOA_HMAC_LEN;
    }

    /* Persist peer (normal saves new pubkey; quick updates last_seen & last_peer_idx) */
    (void)iccoa_crypto_save_peer(sess->crypto, req.id, req.id_len, phone_auth_pk, req.model);

    /* Pack final UCar AUTH_RESPONSE packet */
    rc = pack_auth_response_packet(req_hdr, &resp, resp_pkt, resp_cap, resp_len);
    if (rc != ICCOA_OK) {
        mbedtls_platform_zeroize(new_key, sizeof(new_key));
        return rc;
    }

    /* Commit session state */
    memcpy(sess->session_key, new_key, ICCOA_SESSION_KEY_LEN);
    mbedtls_platform_zeroize(new_key, sizeof(new_key));
    sess->has_session_key       = true;
    sess->confirmed             = false;
    sess->was_quick_reconnect   = !normal_conn;
    sess->negotiated_work_modes = selected_wm;
    sess->peer_id_len           = ICCOA_MIN(req.id_len, sizeof(sess->peer_id));
    memcpy(sess->peer_id, req.id, sess->peer_id_len);
    snprintf(sess->peer_model, sizeof(sess->peer_model), "%s", req.model);
    snprintf(sess->peer_product_name, sizeof(sess->peer_product_name), "%s",
             req.has_product_name ? req.product_name : "");
    return ICCOA_OK;
}

int iccoa_auth_handle_confirm(iccoa_auth_session_t *sess,
                              const uint8_t *confirm_body, size_t confirm_body_len) {
    if (!sess || (!confirm_body && confirm_body_len > 0)) {
        return ICCOA_ERR_INVAL;
    }
    if (!sess->has_session_key) {
        return ICCOA_ERR_PROTO;
    }
    iccoa_pb_auth_confirm_t cfm;
    int rc = iccoa_pb_decode_auth_confirm(confirm_body, confirm_body_len, &cfm);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (!cfm.cipher || cfm.cipher_len == 0) {
        return ICCOA_ERR_PROTO;
    }

    uint8_t pt[512];
    size_t pt_len = 0;
    rc = iccoa_gcm_decrypt_payload(sess->session_key, cfm.cipher, cfm.cipher_len,
                                   pt, sizeof(pt) - 1u, &pt_len);
    if (rc != ICCOA_OK) {
        return rc;
    }
    size_t copy_len = ICCOA_MIN(pt_len, sizeof(sess->connection_info) - 1u);
    memcpy(sess->connection_info, pt, copy_len);
    sess->connection_info[copy_len] = '\0';
    sess->confirmed = true;
    return ICCOA_OK;
}

int iccoa_auth_handle_packet(iccoa_auth_session_t *sess,
                             const uint8_t *pkt, size_t pkt_len,
                             uint8_t *resp_pkt, size_t resp_cap, size_t *resp_len) {
    if (!sess || !pkt || pkt_len < ICCOA_UCAR_HEADER_SIZE || !resp_len) {
        return ICCOA_ERR_INVAL;
    }
    *resp_len = 0;
    iccoa_ucar_header_t hdr;
    int rc = iccoa_ucar_unpack_header(pkt, &hdr);
    if (rc != ICCOA_OK) {
        return rc;
    }
    if (hdr.total_len != pkt_len) {
        return ICCOA_ERR_PROTO;
    }
    if (hdr.category != ICCOA_CAT_AUTH || hdr.data_format != ICCOA_FMT_PB3) {
        return ICCOA_ERR_PROTO;
    }
    const uint8_t *body = pkt + ICCOA_UCAR_HEADER_SIZE;
    size_t body_len = pkt_len - ICCOA_UCAR_HEADER_SIZE;

    if (hdr.method == ICCOA_AUTH_METHOD_REQUEST) {
        return iccoa_auth_handle_request(sess, &hdr, body, body_len, resp_pkt, resp_cap, resp_len);
    }
    if (hdr.method == ICCOA_AUTH_METHOD_CONFIRM) {
        return iccoa_auth_handle_confirm(sess, body, body_len);
    }
    return ICCOA_ERR_UNSUPPORTED;
}

/* ============================================================================
 * Multi-Brand ICCOA Smartphone Identification (unified brand_id 0..6)
 * ============================================================================ */

static bool brand_starts_with_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix != '\0') {
        if (*s == '\0') return false;
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

static bool brand_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

/* Matches Xiaomi 2021+ numeric model pattern ^2[1-9][01][0-9][0-9A-Za-z]{4,} (e.g. 23116PN5BC) */
static bool brand_is_xiaomi_numeric_model(const char *m) {
    if (!m) return false;
    if (m[0] != '2') return false;
    if (m[1] < '1' || m[1] > '9') return false;
    if (m[2] != '0' && m[2] != '1') return false;
    if (m[3] < '0' || m[3] > '9') return false;
    size_t tail = 0u;
    for (const char *p = m + 4; *p != '\0'; p++) {
        if (!isalnum((unsigned char)*p)) return false;
        tail++;
    }
    return tail >= 4u;
}

uint8_t iccoa_brand_detect(const char *peer_model,
                           const char *peer_product_name,
                           uint16_t last_probed_vid) {
    const char *m = peer_model ? peer_model : "";
    const char *p = peer_product_name ? peer_product_name : "";

    /* Level 1: Deterministic AUTH peer_model + peer_product_name rules */
    if (m[0] != '\0' || p[0] != '\0') {
        /* 1. Samsung */
        if (brand_starts_with_ci(m, "SM-") || brand_starts_with_ci(m, "SC-") ||
            brand_starts_with_ci(m, "SHV-") || brand_starts_with_ci(m, "GT-") ||
            brand_contains_ci(m, "SAMSUNG") || brand_contains_ci(m, "GALAXY") ||
            brand_contains_ci(p, "SAMSUNG") || brand_contains_ci(p, "GALAXY")) {
            return (uint8_t)ICCOA_BRAND_SAMSUNG;
        }

        /* 2. Xiaomi / Redmi / POCO */
        if (brand_contains_ci(m, "XIAOMI") || brand_contains_ci(m, "REDMI") ||
            brand_contains_ci(m, "POCO") || brand_starts_with_ci(m, "MI ") ||
            brand_starts_with_ci(m, "M20") || brand_starts_with_ci(m, "M21") ||
            brand_is_xiaomi_numeric_model(m) ||
            brand_contains_ci(p, "XIAOMI") || brand_contains_ci(p, "REDMI") ||
            brand_contains_ci(p, "POCO")) {
            return (uint8_t)ICCOA_BRAND_XIAOMI;
        }

        /* 3. vivo / iQOO (check explicit vivo/iQOO & PD+digit board codes before OPPO PD+alpha) */
        if (brand_contains_ci(m, "VIVO") || brand_contains_ci(m, "IQOO") ||
            brand_contains_ci(p, "VIVO") || brand_contains_ci(p, "IQOO") ||
            ((brand_starts_with_ci(m, "V2") || brand_starts_with_ci(m, "V1")) &&
             isdigit((unsigned char)m[2])) ||
            (brand_starts_with_ci(m, "PD") && isdigit((unsigned char)m[2]))) {
            return (uint8_t)ICCOA_BRAND_VIVO;
        }

        /* 4. OPPO / OnePlus / Realme */
        if (brand_contains_ci(m, "OPPO") || brand_contains_ci(m, "ONEPLUS") ||
            brand_contains_ci(m, "REALME") ||
            brand_contains_ci(p, "OPPO") || brand_contains_ci(p, "ONEPLUS") ||
            brand_contains_ci(p, "REALME") ||
            brand_starts_with_ci(m, "CPH") || brand_starts_with_ci(m, "PG") ||
            brand_starts_with_ci(m, "PH")  || brand_starts_with_ci(m, "PK") ||
            brand_starts_with_ci(m, "PJ")  || brand_starts_with_ci(m, "PE") ||
            brand_starts_with_ci(m, "PL")  || brand_starts_with_ci(m, "RMX") ||
            brand_starts_with_ci(m, "LE2") || brand_starts_with_ci(m, "NE2") ||
            brand_starts_with_ci(m, "IN2") || brand_starts_with_ci(m, "KB2") ||
            (brand_starts_with_ci(m, "PD") && isalpha((unsigned char)m[2]))) {
            return (uint8_t)ICCOA_BRAND_OPPO;
        }

        /* 5. Honor */
        if (brand_contains_ci(m, "HONOR") || brand_contains_ci(p, "HONOR") ||
            brand_starts_with_ci(m, "BVL") || brand_starts_with_ci(m, "PGT") ||
            brand_starts_with_ci(m, "ELP") || brand_starts_with_ci(m, "REA") ||
            brand_starts_with_ci(m, "MAG") || brand_starts_with_ci(m, "FRI") ||
            brand_starts_with_ci(m, "VER") || brand_starts_with_ci(m, "FNE") ||
            brand_starts_with_ci(m, "PTP") || brand_starts_with_ci(m, "MBH")) {
            return (uint8_t)ICCOA_BRAND_HONOR;
        }

        /* 6. Meizu */
        if (brand_contains_ci(m, "MEIZU") || brand_contains_ci(p, "MEIZU") ||
            brand_starts_with_ci(m, "MZ-") ||
            ((brand_starts_with_ci(m, "M4") || brand_starts_with_ci(m, "M3")) &&
             isdigit((unsigned char)m[2]))) {
            return (uint8_t)ICCOA_BRAND_MEIZU;
        }
    }

    /* Level 2: Fallback via pre-AOA USB VID */
    switch (last_probed_vid) {
        case 0x04E8u: return (uint8_t)ICCOA_BRAND_SAMSUNG;
        case 0x2717u: return (uint8_t)ICCOA_BRAND_XIAOMI;
        case 0x22D9u:
        case 0x2A70u:
        case 0x2AE5u: return (uint8_t)ICCOA_BRAND_OPPO;
        case 0x2D95u: return (uint8_t)ICCOA_BRAND_VIVO;
        case 0x29A9u:
        case 0x351Du:
        case 0x12D1u: return (uint8_t)ICCOA_BRAND_HONOR;
        case 0x2A45u: return (uint8_t)ICCOA_BRAND_MEIZU;
        default:      return (uint8_t)ICCOA_BRAND_GENERIC;
    }
}

const char *iccoa_brand_name(uint8_t brand_id) {
    switch (brand_id) {
        case ICCOA_BRAND_SAMSUNG:    return "samsung";
        case ICCOA_BRAND_XIAOMI:     return "xiaomi";
        case ICCOA_BRAND_OPPO:       return "oppo";
        case ICCOA_BRAND_VIVO:       return "vivo";
        case ICCOA_BRAND_HONOR:      return "honor";
        case ICCOA_BRAND_MEIZU:      return "meizu";
        case ICCOA_BRAND_FULLSCREEN: return "fullscreen";
        default:                     return "generic";
    }
}
