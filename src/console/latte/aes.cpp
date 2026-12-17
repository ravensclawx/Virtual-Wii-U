#include "console/latte/aes.h"
#include "console/memory.h"
#include <cstring>
#include <vector>
#include <openssl/evp.h>

namespace console {

uint32_t Aes::Read32(uint32_t offset) const {
    switch (offset) {
    case 0x00: return ctrl_;
    case 0x04: return src_;
    case 0x08: return dst_;
    default: return 0;
    }
}

bool Aes::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: { // AES_CTRL
        bool irq = false;
        ctrl_ = val;
        if (val & 0x80000000u) { // EXEC
            uint32_t blocks = (val & 0xFFFu) + 1u;
            uint32_t len = blocks * 16u;
            bool enableAes = (val & 0x10000000u) != 0;
            bool decrypt = (val & 0x08000000u) != 0;
            bool chainIv = (val & 0x00001000u) != 0;
            std::vector<uint8_t> inBuf(len), outBuf(len);
            bus_.DmaRead(src_, inBuf.data(), len);
            if (enableAes) {
                uint8_t iv[16];
                std::memcpy(iv, chainIv ? chainIv_.data() : iv_.data(), 16);
                EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
                int outLen = 0, finLen = 0;
                if (decrypt) {
                    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key_.data(), iv);
                    EVP_CIPHER_CTX_set_padding(ctx, 0);
                    EVP_DecryptUpdate(ctx, outBuf.data(), &outLen, inBuf.data(), (int)len);
                    EVP_DecryptFinal_ex(ctx, outBuf.data() + outLen, &finLen);
                    std::memcpy(chainIv_.data(), inBuf.data() + len - 16, 16);
                } else {
                    EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key_.data(), iv);
                    EVP_CIPHER_CTX_set_padding(ctx, 0);
                    EVP_EncryptUpdate(ctx, outBuf.data(), &outLen, inBuf.data(), (int)len);
                    EVP_EncryptFinal_ex(ctx, outBuf.data() + outLen, &finLen);
                    std::memcpy(chainIv_.data(), outBuf.data() + len - 16, 16);
                }
                EVP_CIPHER_CTX_free(ctx);
            } else {
                outBuf = inBuf;
            }
            bus_.DmaWrite(dst_, outBuf.data(), len);
            src_ += len;
            dst_ += len;
            ctrl_ = (ctrl_ & ~0x80000000u) | 0x00000FFFu; // remaining blocks wraps to 0xFFF on completion
            if (val & 0x40000000u) irq = true; // IRQ 2 = AES
        }
        return irq;
    }
    case 0x04: src_ = val; return false;
    case 0x08: dst_ = val; return false;
    case 0x0C: { // AES_KEY FIFO (shift left 4 bytes)
        std::memmove(key_.data(), key_.data() + 4, 12);
        key_[12] = uint8_t(val >> 24);
        key_[13] = uint8_t(val >> 16);
        key_[14] = uint8_t(val >> 8);
        key_[15] = uint8_t(val);
        return false;
    }
    case 0x10: { // AES_IV FIFO (shift left 4 bytes)
        std::memmove(iv_.data(), iv_.data() + 4, 12);
        iv_[12] = uint8_t(val >> 24);
        iv_[13] = uint8_t(val >> 16);
        iv_[14] = uint8_t(val >> 8);
        iv_[15] = uint8_t(val);
        return false;
    }
    default: return false;
    }
}

} // namespace console
