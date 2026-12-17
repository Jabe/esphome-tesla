#pragma once

#include <cstddef>
#include <cstdint>

#include <mbedtls/build_info.h>
#include <mbedtls/pk.h>

// mbedTLS 4 (ESP-IDF 6, ESPHome >= 2026.12) dropped the ECDH, ECP, GCM, SHA and
// CTR_DRBG APIs; PSA Crypto replaces them. ESP-IDF 5 keeps the classic calls.
#if MBEDTLS_VERSION_MAJOR < 4
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif

namespace TeslaBLE
{
  static constexpr size_t EC_PUBLIC_KEY_SIZE = 65; // 0x04 || X || Y
  static constexpr size_t EC_SECRET_SIZE = 32;
  static constexpr size_t AES_KEY_SIZE = 16;
  static constexpr size_t GCM_NONCE_SIZE = 12;
  static constexpr size_t GCM_TAG_SIZE = 16;
  static constexpr size_t SHA1_SIZE = 20;
  static constexpr size_t SHA256_SIZE = 32;

  // All functions return 0 on success, otherwise an mbedTLS or PSA error code.

  int sha1(const uint8_t *input, size_t input_length, uint8_t output[SHA1_SIZE]);
  int sha256(const uint8_t *input, size_t input_length, uint8_t output[SHA256_SIZE]);

  int aesGcmEncrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    uint8_t tag[GCM_TAG_SIZE]);

  // Also succeeds when the tag does not match: the caller decides, based on tag_matches.
  int aesGcmDecrypt(const uint8_t key[AES_KEY_SIZE], const uint8_t nonce[GCM_NONCE_SIZE],
                    const uint8_t *aad, size_t aad_length,
                    const uint8_t *input, size_t input_length,
                    uint8_t *output, size_t output_size, size_t *output_length,
                    const uint8_t tag[GCM_TAG_SIZE], bool *tag_matches);

  // The P-256 key pair that the car knows this device by.
  class PrivateKey
  {
  public:
    PrivateKey();
    ~PrivateKey();
    PrivateKey(const PrivateKey &) = delete;
    PrivateKey &operator=(const PrivateKey &) = delete;

    int generate();
    // PEM (length includes the terminating NUL) or DER.
    int load(const uint8_t *input, size_t input_length);
    // Writes NUL-terminated SEC1 PEM, the format stored in NVS.
    int writePem(uint8_t *output, size_t output_size) const;
    int writePublicKey(uint8_t *output, size_t output_size, size_t *output_length) const;
    bool isInitialized() const;
    // ECDH with an uncompressed P-256 point; the secret is the X coordinate.
    int deriveSecret(const uint8_t *peer_key, size_t peer_key_length,
                     uint8_t secret[EC_SECRET_SIZE]) const;

  private:
    void reset();

    mbedtls_pk_context pk_;
#if MBEDTLS_VERSION_MAJOR < 4
    int seed();

    mbedtls_entropy_context entropy_;
    mutable mbedtls_ctr_drbg_context drbg_;
    bool seeded_ = false;
#endif
  };
} // namespace TeslaBLE
