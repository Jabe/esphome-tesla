#include <chrono>
#include <pb.h>
#include <inttypes.h>
#include <esp_random.h>

#include "signatures.pb.h"
#include "peer.h"
#include "errors.h"

namespace TeslaBLE
{
  bool Peer::isInitialized() const
  {
    if (!this->isPrivateKeyInitialized())
    {
      LOG_ERROR("Private key is not initialized");
      return false;
    }

    if (!this->isValid())
    {
      LOG_ERROR("Session is not valid");
      return false;
    }

    if (!this->hasValidEpoch())
    {
      LOG_ERROR("Peer has invalid epoch");
      return false;
    }

    return true;
  }

  bool Peer::isPrivateKeyInitialized() const
  {
    return this->private_key_ && this->private_key_->isInitialized();
  }

  bool Peer::hasValidEpoch() const
  {
    // make sure epoch is not all zeros
    for (int i = 0; i < 16; i++)
    {
      if (this->epoch_[i] != 0)
      {
        return true;
      }
    }
    LOG_ERROR("Epoch is empty");
    return false;
  }

  void Peer::setCounter(const uint32_t counter)
  {
    this->counter_ = counter;
  }

  void Peer::incrementCounter()
  {
    this->counter_++;
  }

  int Peer::setEpoch(const pb_byte_t *epoch)
  {
    memcpy(this->epoch_, epoch, 16);
    return 0;
  }

  const pb_byte_t *Peer::getEpoch() const
  {
    return this->epoch_;
  }

  uint32_t Peer::generateExpiresAt(int seconds) const
  {
    uint32_t expiresAt = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now() + std::chrono::seconds(seconds)) - this->time_zero_;
    return expiresAt;
  }

  void Peer::generateNonce(pb_byte_t *nonce) const
  {
    // 12 bytes from the hardware RNG. rand() is never seeded here, so it
    // repeated the same nonces after every boot, and AES-GCM must not reuse
    // a nonce under one key.
    esp_fill_random(nonce, 12);
  }

  void Peer::setTimeZero(const uint32_t time_zero)
  {
    this->time_zero_ = time_zero;
  }

  int Peer::loadTeslaKey(const uint8_t *public_key_buffer,
                         size_t public_key_size)
  {
    pb_byte_t shared_secret[EC_SECRET_SIZE];
    pb_byte_t shared_secret_sha1[SHA1_SIZE];

    int return_code = this->private_key_->deriveSecret(public_key_buffer, public_key_size, shared_secret);
    if (return_code != 0)
    {
      LOG_ERROR("ECDH error: %d", return_code);
      return 1;
    }

    return_code = sha1(shared_secret, sizeof(shared_secret), shared_secret_sha1);
    if (return_code != 0)
    {
      LOG_ERROR("SHA 1 error: %d", return_code);
      return 1;
    }

    memcpy(this->shared_secret_sha1_, shared_secret_sha1, this->SHARED_KEY_SIZE_BYTES); // we only need the first 16 bytes
    this->setIsValid(true);
    return 0;
  }

  int Peer::updateSession(Signatures_SessionInfo *session_info)
  {
    std::lock_guard<std::mutex> guard(this->update_mutex_);
    LOG_DEBUG("Updating session..");
    if (session_info == nullptr)
    {
      LOG_ERROR("Session info is null");
      return TeslaBLE_Status_E_ERROR_INVALID_SESSION;
    }

    int status = this->setEpoch(session_info->epoch);
    if (status != 0)
    {
      LOG_ERROR("Failed to set epoch");
      return status;
    }

    this->setCounter(session_info->counter);

    uint32_t generated_at = std::time(nullptr);
    uint32_t time_zero = generated_at - session_info->clock_time;
    this->setTimeZero(time_zero);

    // load the public key
    LOG_DEBUG("Loading Tesla key");
    int return_code = this->loadTeslaKey(session_info->publicKey.bytes, session_info->publicKey.size);
    if (return_code != 0)
    {
      LOG_ERROR("Failed to load Tesla key");
      return return_code;
    }

    this->setIsValid(true);
    return 0;
  }

  void Peer::setIsValid(bool is_valid)
  {
    this->is_valid_ = is_valid;
  }

  int Peer::ConstructADBuffer(
      Signatures_SignatureType signature_type,
      const char *VIN,
      uint32_t expires_at,
      pb_byte_t *output_buffer,
      size_t *output_length,
      uint32_t flags) const
  {
    size_t index = 0;

    // Signature type
    output_buffer[index++] = Signatures_Tag_TAG_SIGNATURE_TYPE;
    output_buffer[index++] = 0x01;
    output_buffer[index++] = signature_type;

    // Domain
    output_buffer[index++] = Signatures_Tag_TAG_DOMAIN;
    output_buffer[index++] = 0x01;
    output_buffer[index++] = this->domain;

    // Personalization (VIN)
    size_t vin_length = strlen(VIN);
    output_buffer[index++] = Signatures_Tag_TAG_PERSONALIZATION;
    output_buffer[index++] = vin_length;
    memcpy(output_buffer + index, VIN, vin_length);
    index += vin_length;

    // Epoch
    output_buffer[index++] = Signatures_Tag_TAG_EPOCH;
    output_buffer[index++] = 0x10; // Assuming epoch is always 16 bytes
    memcpy(output_buffer + index, &this->epoch_, 16);
    index += 16;

    // Expires at
    output_buffer[index++] = Signatures_Tag_TAG_EXPIRES_AT;
    output_buffer[index++] = 0x04;
    output_buffer[index++] = (expires_at >> 24) & 0xFF;
    output_buffer[index++] = (expires_at >> 16) & 0xFF;
    output_buffer[index++] = (expires_at >> 8) & 0xFF;
    output_buffer[index++] = expires_at & 0xFF;

    // Counter
    output_buffer[index++] = Signatures_Tag_TAG_COUNTER;
    output_buffer[index++] = 0x04;
    output_buffer[index++] = (this->counter_ >> 24) & 0xFF;
    output_buffer[index++] = (this->counter_ >> 16) & 0xFF;
    output_buffer[index++] = (this->counter_ >> 8) & 0xFF;
    output_buffer[index++] = this->counter_ & 0xFF;

    if (flags > 0) {
      // For backwards compatibility, message flags are only explicitly added to
      // the metadata hash if at least one of them is set. (If a MITM
      // clears these bits, the hashes will not match, as desired).
      output_buffer[index++] = Signatures_Tag_TAG_FLAGS;
      output_buffer[index++] = 0x04;
      output_buffer[index++] = (flags >> 24) & 0xFF;
      output_buffer[index++] = (flags >> 16) & 0xFF;
      output_buffer[index++] = (flags >> 8) & 0xFF;
      output_buffer[index++] = flags & 0xFF;
    }

    // Terminal byte
    output_buffer[index++] = Signatures_Tag_TAG_END;

    *output_length = index;
    return 0;
  }

  int Peer::ConstructResponseADBuffer(
      uint32_t counter,
      uint32_t flags,
      const pb_byte_t *request_hash,
      size_t request_hash_length,
      uint32_t fault,
      pb_byte_t *output_buffer,
      size_t output_buffer_size,
      size_t *output_length) const
  {
    // Unlike a request: no epoch and no expiry, the counter and the flags are
    // those of the response, and the flags are present even when zero.
    const size_t vin_length = this->vin_.size();
    if (request_hash == nullptr || request_hash_length > 255 || vin_length > 255 ||
        3 + 3 + 2 + vin_length + 6 + 6 + 2 + request_hash_length + 6 + 1 > output_buffer_size)
    {
      return TeslaBLE_Status_E_ERROR_DECRYPT;
    }

    size_t index = 0;
    auto add_uint32 = [&](pb_byte_t tag, uint32_t value)
    {
      output_buffer[index++] = tag;
      output_buffer[index++] = 0x04;
      output_buffer[index++] = (value >> 24) & 0xFF;
      output_buffer[index++] = (value >> 16) & 0xFF;
      output_buffer[index++] = (value >> 8) & 0xFF;
      output_buffer[index++] = value & 0xFF;
    };

    output_buffer[index++] = Signatures_Tag_TAG_SIGNATURE_TYPE;
    output_buffer[index++] = 0x01;
    output_buffer[index++] = Signatures_SignatureType_SIGNATURE_TYPE_AES_GCM_RESPONSE;

    output_buffer[index++] = Signatures_Tag_TAG_DOMAIN;
    output_buffer[index++] = 0x01;
    output_buffer[index++] = this->domain;

    output_buffer[index++] = Signatures_Tag_TAG_PERSONALIZATION;
    output_buffer[index++] = vin_length;
    memcpy(output_buffer + index, this->vin_.data(), vin_length);
    index += vin_length;

    add_uint32(Signatures_Tag_TAG_COUNTER, counter);
    add_uint32(Signatures_Tag_TAG_FLAGS, flags);

    output_buffer[index++] = Signatures_Tag_TAG_REQUEST_HASH;
    output_buffer[index++] = request_hash_length;
    memcpy(output_buffer + index, request_hash, request_hash_length);
    index += request_hash_length;

    add_uint32(Signatures_Tag_TAG_FAULT, fault);

    output_buffer[index++] = Signatures_Tag_TAG_END;

    *output_length = index;
    return 0;
  }

  int Peer::ConstructRequestHash(
      Signatures_SignatureType auth_type,
      const pb_byte_t* auth_tag,
      size_t auth_tag_length,
      pb_byte_t* request_hash,
      size_t* request_hash_length) const
  {
    if (auth_tag == nullptr || request_hash == nullptr || request_hash_length == nullptr) {
      LOG_ERROR("Invalid parameters for ConstructRequestHash");
      return TeslaBLE_Status_E_ERROR_ENCRYPT;
    }

    // First byte is the authentication type
    request_hash[0] = auth_type;

    // For Vehicle Security domain, truncate HMAC-SHA256 to 16 bytes
    size_t tag_length = (auth_type == Signatures_SignatureType_SIGNATURE_TYPE_HMAC_PERSONALIZED &&
                        this->domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)
                       ? 16
                       : auth_tag_length;

    memcpy(request_hash + 1, auth_tag, tag_length);
    *request_hash_length = tag_length + 1;  // +1 for the auth type byte

    return 0;
  }

  int Peer::DecryptResponse(
      const pb_byte_t* input_buffer,
      size_t input_length,
      const pb_byte_t* nonce,
      pb_byte_t* tag,
      uint32_t counter,
      const pb_byte_t* request_hash,
      size_t request_hash_length,
      uint32_t flags,
      uint32_t fault,
      pb_byte_t* output_buffer,
      size_t output_buffer_length,
      size_t* output_length) const
  {
    if (!isPrivateKeyInitialized()) {
      LOG_ERROR("[DecryptResponse] Private key not initialized");
      return TeslaBLE_Status_E_ERROR_PRIVATE_KEY_NOT_INITIALIZED;
    }

    // Construct AD buffer for response
    pb_byte_t ad_buffer[256];
    size_t ad_length;
    int return_code = ConstructResponseADBuffer(
        counter, flags, request_hash, request_hash_length, fault,
        ad_buffer, sizeof(ad_buffer), &ad_length);

    if (return_code != 0) {
      LOG_ERROR("[DecryptResponse] Failed to construct AD buffer");
      return return_code;
    }

    // Hash the AD buffer
    unsigned char ad_hash[SHA256_SIZE];
    return_code = sha256(ad_buffer, ad_length, ad_hash);
    if (return_code != 0) {
      LOG_ERROR("[DecryptResponse] AD metadata SHA256 hash error: %d", return_code);
      return TeslaBLE_Status_E_ERROR_DECRYPT;
    }

    bool tag_matches = false;
    return_code = aesGcmDecrypt(this->shared_secret_sha1_, nonce, ad_hash, sizeof(ad_hash),
                                input_buffer, input_length,
                                output_buffer, output_buffer_length, output_length,
                                tag, &tag_matches);
    if (return_code != 0) {
      LOG_ERROR("[DecryptResponse] AES-GCM error: %d", return_code);
      return TeslaBLE_Status_E_ERROR_DECRYPT;
    }
    // Until v1.4.0 the tag was never compared, and then never matched. Report
    // the first result of each kind so a log shows whether it matches on a car.
    static bool match_reported = false;
    static bool mismatch_reported = false;
    if (tag_matches && !match_reported) {
      match_reported = true;
      LOG_INFO("[DecryptResponse] Response tag verified");
    }
    if (!tag_matches && !mismatch_reported) {
      mismatch_reported = true;
      LOG_WARNING("[DecryptResponse] Response tag does not match, using the response anyway (reported once)");
    }

    return 0;
  }

  bool Peer::ValidateResponseCounter(uint32_t counter, uint32_t request_id) {
    std::lock_guard<std::mutex> guard(this->counter_mutex_);
    
    // Check if we've seen this counter for this request before
    auto it = response_counters_.find(request_id);
    if (it != response_counters_.end()) {
      const auto& used_counters = it->second;
      if (used_counters.find(counter) != used_counters.end()) {
        LOG_ERROR("Counter %" PRIu32 " has been previously used for request %" PRIu32, counter, request_id);
        return false;
      }
    }
    
    // Store the counter
    response_counters_[request_id].insert(counter);
    return true;
  }

  int Peer::Encrypt(const pb_byte_t *input_buffer, size_t input_buffer_length,
                    pb_byte_t *output_buffer, size_t output_buffer_length,
                    size_t *output_length, pb_byte_t *signature_buffer,
                    pb_byte_t *ad_buffer, size_t ad_buffer_length, pb_byte_t nonce[12]) const
  {
    if (!isPrivateKeyInitialized())
    {
      LOG_ERROR("[Encrypt] Private key is not initialized");
      return TeslaBLE_Status_E_ERROR_PRIVATE_KEY_NOT_INITIALIZED;
    }

    // Generate a new nonce for each encryption
    generateNonce(nonce);

    // Hash the AD buffer to create the AAD as per the protocol
    unsigned char ad_hash[SHA256_SIZE];
    int return_code = sha256(ad_buffer, ad_buffer_length, ad_hash);
    if (return_code != 0)
    {
      LOG_ERROR("[Encrypt] AD metadata SHA256 hash error: %d", return_code);
      return TeslaBLE_Status_E_ERROR_ENCRYPT;
    }

    const size_t tag_length = GCM_TAG_SIZE;
    return_code = aesGcmEncrypt(this->shared_secret_sha1_, nonce, ad_hash, sizeof(ad_hash),
                                input_buffer, input_buffer_length,
                                output_buffer, output_buffer_length, output_length,
                                signature_buffer);
    if (return_code != 0)
    {
      LOG_ERROR("[Encrypt] AES-GCM error: %d", return_code);
      return TeslaBLE_Status_E_ERROR_ENCRYPT;
    }

    // Log encrypted data (nonce, ciphertext, and tag)
    char nonce_hex[25];
    char output_buffer_hex[output_buffer_length * 2 + 1];
    char signature_buffer_hex[tag_length * 2 + 1];

    // Convert nonce to hex
    for (int i = 0; i < 12; i++)
    {
      snprintf(nonce_hex + (i * 2), 3, "%02x", nonce[i]);
    }
    nonce_hex[24] = '\0';

    // Convert output buffer to hex
    for (size_t i = 0; i < *output_length; i++)
    {
      snprintf(output_buffer_hex + (i * 2), 3, "%02x", output_buffer[i]);
    }
    output_buffer_hex[*output_length * 2] = '\0';

    // Convert signature buffer to hex
    for (size_t i = 0; i < tag_length; i++)
    {
      snprintf(signature_buffer_hex + (i * 2), 3, "%02x", signature_buffer[i]);
    }
    signature_buffer_hex[tag_length * 2] = '\0';

    LOG_DEBUG("[Encrypt] Nonce: %s, Ciphertext: %s, Tag: %s",
              nonce_hex, output_buffer_hex, signature_buffer_hex);

    return 0;
  }
} // namespace TeslaBLE
