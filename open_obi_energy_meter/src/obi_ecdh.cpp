#include "obi_ecdh.h"
#include <psa/crypto.h>

static volatile mbedtls_svc_key_id_t s_key = MBEDTLS_SVC_KEY_ID_INIT;
static bool s_haveKey = false;
static bool s_cryptoInit = false;

static bool ensure_crypto() {
  if (s_cryptoInit) return true;
  s_cryptoInit = psa_crypto_init() == PSA_SUCCESS;
  return s_cryptoInit;
}

bool obi_ecdh_generate(uint8_t out_pub64[64]) {
  if (!ensure_crypto()) return false;
  if (s_haveKey) {
    psa_destroy_key((mbedtls_svc_key_id_t)s_key);
    s_key = MBEDTLS_SVC_KEY_ID_INIT;
    s_haveKey = false;
  }
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT | PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
  mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
  if (psa_generate_key(&attr, &key) != PSA_SUCCESS) return false;
  uint8_t buf[65]; size_t olen = 0;
  if (psa_export_public_key(key, buf, sizeof(buf), &olen) != PSA_SUCCESS) {
    psa_destroy_key(key);
    return false;
  }
  if (olen != 65 || buf[0] != 0x04) {                 // 0x04 || X(32) || Y(32)
    psa_destroy_key(key);
    return false;
  }
  memcpy(out_pub64, buf + 1, 64);                     // strip the 0x04 prefix -> raw X||Y
  s_key = key;
  s_haveKey = true;
  return true;
}

bool obi_ecdh_compute(const uint8_t peer_pub64[64], uint8_t out_secret32[32]) {
  if (!ensure_crypto() || !s_haveKey) return false;
  uint8_t buf[65]; buf[0] = 0x04; memcpy(buf + 1, peer_pub64, 64);
  size_t olen = 0;
  psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, (mbedtls_svc_key_id_t)s_key,
                                          buf, sizeof(buf), out_secret32, 32, &olen);
  return st == PSA_SUCCESS && olen == 32;             // out_secret32 = shared X (big-endian)
}
