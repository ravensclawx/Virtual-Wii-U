/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include "device_encryption.h"

#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <cassert>

#include "device.h"
#include "utils.h"

struct WfsBlockIV {
  uint32_be_t iv[4];
};

namespace {

void AesCbcInPlace(bool encrypt, const uint8_t* key, const uint8_t* iv, uint8_t* data, size_t len) {
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int outl = 0, finl = 0;
  EVP_CipherInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, iv, encrypt ? 1 : 0);
  EVP_CIPHER_CTX_set_padding(ctx, 0);
  EVP_CipherUpdate(ctx, data, &outl, data, static_cast<int>(len));
  EVP_CipherFinal_ex(ctx, data + outl, &finl);
  EVP_CIPHER_CTX_free(ctx);
}

}  // namespace

DeviceEncryption::DeviceEncryption(std::shared_ptr<Device> device, std::vector<std::byte> key)
    : device_(device), key_(std::move(key)) {}

// static
void DeviceEncryption::HashData(std::initializer_list<std::span<const std::byte>> data,
                                const std::span<std::byte>& hash) {
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr);
  for (auto& data_part : data) {
    if (!data_part.empty()) {
      EVP_DigestUpdate(ctx, data_part.data(), data_part.size());
    }
  }
  unsigned int outl = 0;
  EVP_DigestFinal_ex(ctx, reinterpret_cast<uint8_t*>(hash.data()), &outl);
  EVP_MD_CTX_free(ctx);
}

// static
void DeviceEncryption::CalculateHash(const std::span<const std::byte>& data, const std::span<std::byte>& hash) {
  bool hash_in_block = data.size() >= hash.size() && data.data() <= hash.data() &&
                       hash.data() + hash.size() <= data.data() + data.size();
  if (hash_in_block)
    std::ranges::fill(hash, std::byte{0xFF});

  HashData({data}, hash);
}

void DeviceEncryption::EncryptBlock(const std::span<std::byte>& data, uint32_t iv) {
  assert(data.size() % device_->SectorSize() == 0);
  auto const sectors_count = static_cast<uint32_t>(data.size() / device_->SectorSize());
  auto _iv = GetIV(sectors_count, iv);
  AesCbcInPlace(true, reinterpret_cast<const uint8_t*>(key_.data()), reinterpret_cast<const uint8_t*>(&_iv),
                reinterpret_cast<uint8_t*>(data.data()), data.size());
}

void DeviceEncryption::DecryptBlock(const std::span<std::byte>& data, uint32_t iv) const {
  assert(data.size() % device_->SectorSize() == 0);
  auto const sectors_count = static_cast<uint32_t>(data.size() / device_->SectorSize());
  auto _iv = GetIV(sectors_count, iv);
  AesCbcInPlace(false, reinterpret_cast<const uint8_t*>(key_.data()), reinterpret_cast<const uint8_t*>(&_iv),
                reinterpret_cast<uint8_t*>(data.data()), data.size());
}

// static
bool DeviceEncryption::CheckHash(const std::span<const std::byte>& data, const std::span<const std::byte>& hash) {
  bool hash_in_block = data.size() >= hash.size() && data.data() <= hash.data() &&
                       hash.data() + hash.size() <= data.data() + data.size();

  std::array<std::byte, DIGEST_SIZE> calculated_hash;
  if (hash_in_block) {
    std::array<std::byte, DIGEST_SIZE> placeholder_hash;
    placeholder_hash.fill(std::byte{0xFF});
    HashData({{data.data(), hash.data()}, placeholder_hash, {hash.data() + hash.size(), data.data() + data.size()}},
             calculated_hash);
  } else {
    HashData({data}, calculated_hash);
  }

  return std::ranges::equal(calculated_hash, hash);
}

WfsBlockIV DeviceEncryption::GetIV(uint32_t sectors_count, uint32_t iv) const {
  WfsBlockIV aes_iv;
  aes_iv.iv[0] = sectors_count * device_->SectorSize();
  aes_iv.iv[1] = iv;
  aes_iv.iv[2] = device_->SectorsCount();
  aes_iv.iv[3] = device_->SectorSize();
  return aes_iv;
}
