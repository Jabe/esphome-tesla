#include "tb_crypto.h"

#if MBEDTLS_VERSION_MAJOR >= 4
#include <psa/crypto.h>
#else
#include <mbedtls/ecdh.h>
#include <mbedtls/ecp.h>
#include <mbedtls/gcm.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#endif

namespace TeslaBLE
{
  PrivateKey::~PrivateKey()
  {
    mbedtls_pk_free(&this->pk_);
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ctr_drbg_free(&this->drbg_);
    mbedtls_entropy_free(&this->entropy_);
#endif
  }

  void PrivateKey::reset()
  {
    mbedtls_pk_free(&this->pk_);
    mbedtls_pk_init(&this->pk_);
  }

  int PrivateKey::writePem(uint8_t *output, size_t output_size) const
  {
    return mbedtls_pk_write_key_pem(&this->pk_, output, output_size);
  }

#if MBEDTLS_VERSION_MAJOR >= 4

  // ESP-IDF calls psa_crypto_init() during startup.

  PrivateKey::PrivateKey()
  {
    mbedtls_pk_init(&this->pk_);
  }

  bool PrivateKey::isInitialized() const
  {
    return PSA_KEY_TYPE_IS_ECC_KEY_PAIR(mbedtls_pk_get_key_type(&this->pk_));
  }

  int PrivateKey::generate()
  {
    this->reset();

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_EXPORT);

    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_status_t status = psa_generate_key(&attributes, &key_id);
    if (status != PSA_SUCCESS)
      return status;

    int return_code = mbedtls_pk_copy_from_psa(key_id, &this->pk_);
    psa_destroy_key(key_id);
    return return_code;
  }

  int PrivateKey::load(const uint8_t *input, size_t input_length)
  {
    this->reset();
    return mbedtls_pk_parse_key(&this->pk_, input, input_length, nullptr, 0);
  }

  int PrivateKey::writePublicKey(uint8_t *output, size_t output_size, size_t *output_length) const
  {
    return mbedtls_pk_write_pubkey_psa(&this->pk_, output, output_size, output_length);
  }

  int PrivateKey::deriveSecret(const uint8_t *peer_key, size_t peer_key_length,
                               uint8_t secret[EC_SECRET_SIZE]) const
  {
    // The PK context only allows signing, so ECDH needs its own short-lived key.
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);

    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    int return_code = mbedtls_pk_import_into_psa(&this->pk_, &attributes, &key_id);
    if (return_code != 0)
      return return_code;

    size_t secret_length = 0;
    psa_status_t status = psa_raw_key_agreement(PSA_ALG_ECDH, key_id, peer_key, peer_key_length,
                                                secret, EC_SECRET_SIZE, &secret_length);
    psa_destroy_key(key_id);
    if (status == PSA_SUCCESS && secret_length != EC_SECRET_SIZE)
      return PSA_ERROR_GENERIC_ERROR;
    return status;
  }

  int sha1(const uint8_t *input, size_t input_length, uint8_t output[SHA1_SIZE])
  {
    size_t length = 0;
    return psa_hash_compute(PSA_ALG_SHA_1, input, input_length, output, SHA1_SIZE, &length);
  }

  int sha256(const uint8_t *input, size_t input_length, uint8_t output[SHA256_SIZE])
  {
    size_t length = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, input, input_length, output, SHA256_SIZE, &length);
  }

  static psa_status_t importAesKey(const uint8_t *key, psa_key_usage_t usage, psa_key_id_t *key_id)
  {
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, AES_KEY_SIZE * 8);
    psa_set_key_usage_flags(&attributes, usage);
    psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
    return psa_import_key(&attributes, key, AES_KEY_SIZE, key_id);
  }

  int aesGcmEncrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    uint8_t tag[GCM_TAG_SIZE])
  {
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_status_t status = importAesKey(key, PSA_KEY_USAGE_ENCRYPT, &key_id);
    if (status != PSA_SUCCESS)
      return status;

    // Multipart, because the one-shot call appends the tag to the ciphertext.
    psa_aead_operation_t operation = PSA_AEAD_OPERATION_INIT;
    uint8_t rest[PSA_AEAD_FINISH_OUTPUT_MAX_SIZE + 1];
    size_t rest_length = 0;
    size_t tag_length = 0;
    status = psa_aead_encrypt_setup(&operation, key_id, PSA_ALG_GCM);
    if (status == PSA_SUCCESS)
      status = psa_aead_set_nonce(&operation, nonce, GCM_NONCE_SIZE);
    if (status == PSA_SUCCESS)
      status = psa_aead_update_ad(&operation, aad, aad_length);
    if (status == PSA_SUCCESS)
      status = psa_aead_update(&operation, input, input_length, output, output_size, output_length);
    if (status == PSA_SUCCESS)
      status = psa_aead_finish(&operation, rest, sizeof(rest), &rest_length, tag, GCM_TAG_SIZE, &tag_length);
    if (status == PSA_SUCCESS && (*output_length != input_length || rest_length != 0))
      status = PSA_ERROR_GENERIC_ERROR;

    psa_aead_abort(&operation);
    psa_destroy_key(key_id);
    return status;
  }

  int aesGcmDecrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    const uint8_t tag[GCM_TAG_SIZE], bool *tag_matches)
  {
    *tag_matches = false;
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_status_t status = importAesKey(key, PSA_KEY_USAGE_DECRYPT, &key_id);
    if (status != PSA_SUCCESS)
      return status;

    psa_aead_operation_t operation = PSA_AEAD_OPERATION_INIT;
    uint8_t rest[PSA_AEAD_VERIFY_OUTPUT_MAX_SIZE + 1];
    size_t rest_length = 0;
    status = psa_aead_decrypt_setup(&operation, key_id, PSA_ALG_GCM);
    if (status == PSA_SUCCESS)
      status = psa_aead_set_nonce(&operation, nonce, GCM_NONCE_SIZE);
    if (status == PSA_SUCCESS)
      status = psa_aead_update_ad(&operation, aad, aad_length);
    if (status == PSA_SUCCESS)
      status = psa_aead_update(&operation, input, input_length, output, output_size, output_length);
    if (status == PSA_SUCCESS && *output_length != input_length)
      status = PSA_ERROR_GENERIC_ERROR;
    if (status == PSA_SUCCESS)
    {
      status = psa_aead_verify(&operation, rest, sizeof(rest), &rest_length, tag, GCM_TAG_SIZE);
      *tag_matches = status == PSA_SUCCESS;
      if (status == PSA_ERROR_INVALID_SIGNATURE)
        status = PSA_SUCCESS;
    }

    psa_aead_abort(&operation);
    psa_destroy_key(key_id);
    return status;
  }

#else // mbedTLS 3

  PrivateKey::PrivateKey()
  {
    mbedtls_pk_init(&this->pk_);
    mbedtls_entropy_init(&this->entropy_);
    mbedtls_ctr_drbg_init(&this->drbg_);
  }

  bool PrivateKey::isInitialized() const
  {
    return mbedtls_pk_can_do(&this->pk_, MBEDTLS_PK_ECKEY);
  }

  int PrivateKey::seed()
  {
    if (this->seeded_)
      return 0;
    int return_code = mbedtls_ctr_drbg_seed(&this->drbg_, mbedtls_entropy_func, &this->entropy_, nullptr, 0);
    this->seeded_ = return_code == 0;
    return return_code;
  }

  int PrivateKey::generate()
  {
    this->reset();
    int return_code = this->seed();
    if (return_code != 0)
      return return_code;
    return_code = mbedtls_pk_setup(&this->pk_, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (return_code != 0)
      return return_code;
    return mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(this->pk_),
                               mbedtls_ctr_drbg_random, &this->drbg_);
  }

  int PrivateKey::load(const uint8_t *input, size_t input_length)
  {
    this->reset();
    int return_code = this->seed();
    if (return_code != 0)
      return return_code;
    return mbedtls_pk_parse_key(&this->pk_, input, input_length, nullptr, 0,
                                mbedtls_ctr_drbg_random, &this->drbg_);
  }

  int PrivateKey::writePublicKey(uint8_t *output, size_t output_size, size_t *output_length) const
  {
    const mbedtls_ecp_keypair *key = mbedtls_pk_ec(this->pk_);
    return mbedtls_ecp_point_write_binary(&key->private_grp, &key->private_Q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                          output_length, output, output_size);
  }

  int PrivateKey::deriveSecret(const uint8_t *peer_key, size_t peer_key_length,
                               uint8_t secret[EC_SECRET_SIZE]) const
  {
    mbedtls_ecp_keypair peer;
    mbedtls_ecdh_context ecdh;
    mbedtls_ecp_keypair_init(&peer);
    mbedtls_ecdh_init(&ecdh);

    size_t secret_length = 0;
    int return_code = mbedtls_ecp_group_load(&peer.private_grp, MBEDTLS_ECP_DP_SECP256R1);
    if (return_code == 0)
      return_code = mbedtls_ecp_point_read_binary(&peer.private_grp, &peer.private_Q, peer_key, peer_key_length);
    if (return_code == 0)
      return_code = mbedtls_ecdh_get_params(&ecdh, mbedtls_pk_ec(this->pk_), MBEDTLS_ECDH_OURS);
    if (return_code == 0)
      return_code = mbedtls_ecdh_get_params(&ecdh, &peer, MBEDTLS_ECDH_THEIRS);
    if (return_code == 0)
      return_code = mbedtls_ecdh_calc_secret(&ecdh, &secret_length, secret, EC_SECRET_SIZE,
                                             mbedtls_ctr_drbg_random, &this->drbg_);
    if (return_code == 0 && secret_length != EC_SECRET_SIZE)
      return_code = MBEDTLS_ERR_ECP_BAD_INPUT_DATA;

    mbedtls_ecdh_free(&ecdh);
    mbedtls_ecp_keypair_free(&peer);
    return return_code;
  }

  int sha1(const uint8_t *input, size_t input_length, uint8_t output[SHA1_SIZE])
  {
    return mbedtls_sha1(input, input_length, output);
  }

  int sha256(const uint8_t *input, size_t input_length, uint8_t output[SHA256_SIZE])
  {
    return mbedtls_sha256(input, input_length, output, 0);
  }

  static int aesGcm(int mode, const uint8_t *key, const uint8_t *nonce,
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    uint8_t *tag)
  {
    mbedtls_gcm_context context;
    mbedtls_gcm_init(&context);

    uint8_t rest[16]; // never needs more than 15 bytes
    size_t rest_length = 0;
    int return_code = mbedtls_gcm_setkey(&context, MBEDTLS_CIPHER_ID_AES, key, AES_KEY_SIZE * 8);
    if (return_code == 0)
      return_code = mbedtls_gcm_starts(&context, mode, nonce, GCM_NONCE_SIZE);
    if (return_code == 0)
      return_code = mbedtls_gcm_update_ad(&context, aad, aad_length);
    if (return_code == 0)
      return_code = mbedtls_gcm_update(&context, input, input_length, output, output_size, output_length);
    if (return_code == 0)
      return_code = mbedtls_gcm_finish(&context, rest, sizeof(rest), &rest_length, tag, GCM_TAG_SIZE);

    mbedtls_gcm_free(&context);
    return return_code;
  }

  int aesGcmEncrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    uint8_t tag[GCM_TAG_SIZE])
  {
    return aesGcm(MBEDTLS_GCM_ENCRYPT, key, nonce, aad, aad_length, input, input_length,
                  output, output_size, output_length, tag);
  }

  int aesGcmDecrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    const uint8_t tag[GCM_TAG_SIZE], bool *tag_matches)
  {
    uint8_t computed_tag[GCM_TAG_SIZE];
    int return_code = aesGcm(MBEDTLS_GCM_DECRYPT, key, nonce, aad, aad_length, input, input_length,
                             output, output_size, output_length, computed_tag);
    uint8_t difference = 0;
    for (size_t i = 0; i < GCM_TAG_SIZE; i++)
      difference |= computed_tag[i] ^ tag[i];
    *tag_matches = return_code == 0 && difference == 0;
    return return_code;
  }

#endif
} // namespace TeslaBLE
