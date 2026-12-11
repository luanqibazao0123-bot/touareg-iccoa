/**
 * @file mbedtls_config_qnx.h
 * @brief Minimal mbedTLS 3.6.2 LTS configuration for touareg-iccoa (QNX 6.6 ARMv7 & Windows host tests)
 *
 * Compile all 20 minimal mbedTLS library/<name>.c sources with:
 *   -DMBEDTLS_CONFIG_FILE='"mbedtls_config_qnx.h"'
 *   -Ithird_party/mbedtls -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library
 *
 * Required library/<name>.c files (20 files):
 *   aes.c asn1parse.c asn1write.c bignum.c bignum_core.c
 *   cipher.c cipher_wrap.c constant_time.c ctr_drbg.c
 *   ecdh.c ecdsa.c ecp.c ecp_curves.c entropy.c
 *   gcm.c hkdf.c md.c platform.c platform_util.c sha256.c
 */
#ifndef ICCOA_MBEDTLS_CONFIG_QNX_H
#define ICCOA_MBEDTLS_CONFIG_QNX_H

/* Platform & Entropy:
 * QNX 6.6 lacks <sys/random.h> / getrandom(), so disable platform entropy and use
 * mbedtls_hardware_poll() implemented in src/iccoa_aeabi.c:
 *   - QNX 6.6 / POSIX : reads /dev/urandom
 *   - Windows host    : calls UCRT rand_s() (Windows CSPRNG, zero extra link libs)
 */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

/* Core multiprecision math & NIST P-256 (secp256r1) */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C

/* SHA-256, HMAC-SHA256 (via MD), HKDF-SHA256, AES-128-GCM */
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_AES_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_GCM_C

#endif /* ICCOA_MBEDTLS_CONFIG_QNX_H */
