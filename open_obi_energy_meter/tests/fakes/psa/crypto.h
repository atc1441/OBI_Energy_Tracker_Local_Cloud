#pragma once
#include <openssl/evp.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>

typedef int psa_status_t;
#define PSA_SUCCESS 0

typedef uint32_t psa_algorithm_t;
#define PSA_ALG_CCM ((psa_algorithm_t)0x05000000)
#define PSA_ALG_AEAD_WITH_SHORTENED_TAG(alg, tag_len) \
  ((psa_algorithm_t)((alg) | (((psa_algorithm_t)(tag_len) & 0xFF) << 16)))

typedef uint16_t psa_key_type_t;
#define PSA_KEY_TYPE_AES 0x2400

typedef uint32_t psa_key_usage_t;
#define PSA_KEY_USAGE_ENCRYPT 0x00000100

typedef uint32_t mbedtls_svc_key_id_t;
#define MBEDTLS_SVC_KEY_ID_INIT 0

typedef struct {
  psa_key_type_t type;
  size_t bits;
  psa_key_usage_t usage;
  psa_algorithm_t alg;
} psa_key_attributes_t;

#define PSA_KEY_ATTRIBUTES_INIT {0, 0, 0, 0}

static uint8_t psa_fake_key[16];
static bool psa_fake_key_valid = false;

inline psa_status_t psa_crypto_init(void) { return PSA_SUCCESS; }

inline void psa_set_key_type(psa_key_attributes_t *attributes, psa_key_type_t type) {
  attributes->type = type;
}

inline void psa_set_key_bits(psa_key_attributes_t *attributes, size_t bits) {
  attributes->bits = bits;
}

inline void psa_set_key_usage_flags(psa_key_attributes_t *attributes,
                                    psa_key_usage_t usage) {
  attributes->usage = usage;
}

inline void psa_set_key_algorithm(psa_key_attributes_t *attributes,
                                  psa_algorithm_t alg) {
  attributes->alg = alg;
}

inline psa_status_t psa_import_key(const psa_key_attributes_t *attributes,
                                   const uint8_t *data, size_t size,
                                   mbedtls_svc_key_id_t *key) {
  if (!attributes || !data || !key) return -1;
  if (attributes->type != PSA_KEY_TYPE_AES || size != 16) return -1;
  memcpy(psa_fake_key, data, 16);
  psa_fake_key_valid = true;
  *key = 1;
  return PSA_SUCCESS;
}

inline psa_status_t psa_destroy_key(mbedtls_svc_key_id_t key) {
  if (key == 1) {
    psa_fake_key_valid = false;
    memset(psa_fake_key, 0, sizeof psa_fake_key);
  }
  return PSA_SUCCESS;
}

inline psa_status_t psa_aead_encrypt(mbedtls_svc_key_id_t key,
                                     psa_algorithm_t alg,
                                     const uint8_t *nonce, size_t nonce_length,
                                     const uint8_t *,
                                     size_t additional_data_length,
                                     const uint8_t *plaintext,
                                     size_t plaintext_length,
                                     uint8_t *ciphertext,
                                     size_t ciphertext_size,
                                     size_t *ciphertext_length) {
  size_t tag_length = (alg >> 16) & 0xFF;
  if (tag_length == 0 || tag_length > 16) tag_length = 4;
  if (key != 1 || !psa_fake_key_valid) return -1;
  if (!nonce || nonce_length != 13) return -1;
  if (additional_data_length != 0) return -1;
  if (!ciphertext || !ciphertext_length) return -1;
  if (plaintext_length && !plaintext) return -1;
  if (ciphertext_size < plaintext_length + tag_length) return -1;

  EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();
  if (!evp) return -1;
  uint8_t tag[16];
  int n = 0;
  bool ok =
      EVP_EncryptInit_ex(evp, EVP_aes_128_ccm(), nullptr, nullptr, nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_CCM_SET_IVLEN, int(nonce_length),
                          nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_CCM_SET_TAG, int(tag_length),
                          nullptr) == 1 &&
      EVP_EncryptInit_ex(evp, nullptr, nullptr, psa_fake_key, nonce) == 1 &&
      EVP_EncryptUpdate(evp, nullptr, &n, nullptr, int(plaintext_length)) == 1 &&
      EVP_EncryptUpdate(evp, ciphertext, &n, plaintext,
                        int(plaintext_length)) == 1 &&
      EVP_EncryptFinal_ex(evp, ciphertext + n, &n) == 1 &&
      EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_CCM_GET_TAG, int(tag_length), tag) == 1;
  EVP_CIPHER_CTX_free(evp);
  if (!ok) return -1;
  memcpy(ciphertext + plaintext_length, tag, tag_length);
  *ciphertext_length = plaintext_length + tag_length;
  return PSA_SUCCESS;
}
