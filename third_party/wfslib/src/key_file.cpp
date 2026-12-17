/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include "key_file.h"

#include <openssl/evp.h>
#include <format>
#include <fstream>

template <class T>
class KeyFileException : public std::exception {
 public:
  KeyFileException(std::string error) : msg_(std::format("{}: {}", typeid(T).name(), error)) {}
  char const* what() const noexcept override { return msg_.data(); }

 private:
  std::string msg_;
};

template <class T>
T* KeyFile::LoadFromFile(std::string_view path, size_t size)
  requires std::is_base_of<KeyFile, T>::value
{
  std::fstream file(path.data(), std::ios::binary | std::ios::in);
  if (file.fail()) {
    throw KeyFileException<T>(std::format("Failed to open key file {}", path));
  }

  std::vector<std::byte> data(size);
  file.read(reinterpret_cast<char*>(data.data()), size);
  if (file.gcount() != static_cast<std::streamsize>(size))
    throw KeyFileException<T>(std::format("key file too small (expected: {}, actual: {})", size, file.gcount()));
  return new T(data);
}

OTP* OTP::LoadFromFile(std::string_view path) {
  return KeyFile::LoadFromFile<OTP>(path, OTP_SIZE);
}

SEEPROM* SEEPROM::LoadFromFile(std::string_view path) {
  return KeyFile::LoadFromFile<SEEPROM>(path, SEEPROM_SIZE);
}

std::vector<std::byte> KeyFile::GetKey(size_t offset, size_t size) const {
  std::vector<std::byte> key(size);
  std::copy(data_.begin() + offset, data_.begin() + offset + size, key.begin());
  return key;
}

std::vector<std::byte> OTP::GetMLCKey() const {
  return GetKey(0x180, 0x10);
}

std::vector<std::byte> OTP::GetUSBSeedEncryptionKey() const {
  return GetKey(0x130, 0x10);
}

std::vector<std::byte> SEEPROM::GetUSBKeySeed() const {
  return GetKey(0xB0, 0x10);
}

std::vector<std::byte> SEEPROM::GetUSBKey(const OTP& otp) const {
  std::vector<std::byte> key(GetUSBKeySeed());
  std::vector<std::byte> enc_key(otp.GetUSBSeedEncryptionKey());
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int outl = 0, finl = 0;
  EVP_EncryptInit_ex(ctx, EVP_aes_128_ecb(), nullptr, reinterpret_cast<const uint8_t*>(enc_key.data()), nullptr);
  EVP_CIPHER_CTX_set_padding(ctx, 0);
  EVP_EncryptUpdate(ctx, reinterpret_cast<uint8_t*>(key.data()), &outl,
                    reinterpret_cast<const uint8_t*>(key.data()), static_cast<int>(key.size()));
  EVP_EncryptFinal_ex(ctx, reinterpret_cast<uint8_t*>(key.data()) + outl, &finl);
  EVP_CIPHER_CTX_free(ctx);
  return key;
}
