// SHA-256 and AES-128 (ECB, CTR, XTS with Nintendo's sector tweak) for b3setup.
// Bulk CTR decryption uses AES-NI when the CPU has it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace b3s {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t n);
    void final(uint8_t out[32]);
    std::string hex_digest();  // finalises
    static std::string hex_of(const void* data, size_t n);

private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t buf_n_ = 0;
    uint64_t len_ = 0;
};

class Aes128 {
public:
    explicit Aes128(const uint8_t key[16]);
    void encrypt_block(const uint8_t in[16], uint8_t out[16]) const;
    void decrypt_block(const uint8_t in[16], uint8_t out[16]) const;
    void ecb_decrypt(uint8_t* data, size_t n) const;  // n multiple of 16
    // CTR: counter = iv_hi (8 bytes, as written) || big-endian block index. `data` starts at
    // block `block_index`; a trailing partial block is allowed.
    void ctr_xor(const uint8_t iv_hi[8], uint64_t block_index, uint8_t* data, size_t n) const;
    const uint8_t* round_keys() const { return rk_; }

private:
    alignas(16) uint8_t rk_[176];
};

// AES-128-XTS decryption of whole sectors, with the tweak as a big-endian sector number (the
// Switch's variant). key = data key (16 bytes) || tweak key (16 bytes).
void xts_decrypt_nintendo(const uint8_t key[32], uint8_t* data, size_t n, uint64_t first_sector, size_t sector_size);

bool cpu_has_aesni();

}  // namespace b3s
