#include "crypto.hpp"

#include <cstdlib>
#include <cstring>
#include <format>

#if defined(__x86_64__) || defined(_M_X64)
#define B3S_X86 1
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace b3s {

// ---------------------------------------------------------------- SHA-256
namespace {
constexpr uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};
inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
}  // namespace

Sha256::Sha256() {
    const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof(h_));
}

void Sha256::block(const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    len_ += n;
    if (buf_n_) {
        size_t k = std::min(n, 64 - buf_n_);
        std::memcpy(buf_ + buf_n_, p, k);
        buf_n_ += k; p += k; n -= k;
        if (buf_n_ == 64) { block(buf_); buf_n_ = 0; }
    }
    for (; n >= 64; p += 64, n -= 64) block(p);
    if (n) { std::memcpy(buf_, p, n); buf_n_ = n; }
}

void Sha256::final(uint8_t out[32]) {
    uint64_t bits = len_ * 8;
    uint8_t pad = 0x80;
    update(&pad, 1);
    uint8_t z = 0;
    while (buf_n_ != 56) update(&z, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    update(lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(h_[i] >> 24); out[4 * i + 1] = (uint8_t)(h_[i] >> 16);
        out[4 * i + 2] = (uint8_t)(h_[i] >> 8); out[4 * i + 3] = (uint8_t)h_[i];
    }
}

std::string Sha256::hex_digest() {
    uint8_t d[32];
    final(d);
    std::string s;
    for (uint8_t b : d) s += std::format("{:02x}", b);
    return s;
}

std::string Sha256::hex_of(const void* data, size_t n) {
    Sha256 h;
    h.update(data, n);
    return h.hex_digest();
}

// ---------------------------------------------------------------- AES-128
namespace {
uint8_t SBOX[256], INV[256];
struct Tables {
    Tables() {
        // Generate the S-box from the multiplicative inverse in GF(2^8) and the affine transform.
        uint8_t p = 1, q = 1;
        do {
            p = p ^ (uint8_t)(p << 1) ^ (p & 0x80 ? 0x1B : 0);
            q ^= q << 1; q ^= q << 2; q ^= q << 4;
            if (q & 0x80) q ^= 0x09;
            uint8_t x = q ^ (uint8_t)((q << 1) | (q >> 7)) ^ (uint8_t)((q << 2) | (q >> 6)) ^
                        (uint8_t)((q << 3) | (q >> 5)) ^ (uint8_t)((q << 4) | (q >> 4));
            SBOX[p] = x ^ 0x63;
        } while (p != 1);
        SBOX[0] = 0x63;
        for (int i = 0; i < 256; i++) INV[SBOX[i]] = (uint8_t)i;
    }
} tables;

inline uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ (x & 0x80 ? 0x1B : 0)); }
inline uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xt(a);
        b >>= 1;
    }
    return r;
}
}  // namespace

Aes128::Aes128(const uint8_t key[16]) {
    static const uint8_t rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36};
    std::memcpy(rk_, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        std::memcpy(t, rk_ + 4 * (i - 1), 4);
        if (i % 4 == 0) {
            uint8_t u = t[0];
            t[0] = SBOX[t[1]] ^ rcon[i / 4 - 1];
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[u];
        }
        for (int k = 0; k < 4; k++) rk_[4 * i + k] = rk_[4 * (i - 4) + k] ^ t[k];
    }
}

void Aes128::encrypt_block(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk_[i];
    for (int r = 1; r <= 10; r++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[i] = SBOX[s[(i + 4 * (i % 4)) % 16]];  // SubBytes + ShiftRows
        if (r < 10)
            for (int c = 0; c < 4; c++) {
                uint8_t* col = t + 4 * c;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = xt(a0) ^ (xt(a1) ^ a1) ^ a2 ^ a3;
                col[1] = a0 ^ xt(a1) ^ (xt(a2) ^ a2) ^ a3;
                col[2] = a0 ^ a1 ^ xt(a2) ^ (xt(a3) ^ a3);
                col[3] = (xt(a0) ^ a0) ^ a1 ^ a2 ^ xt(a3);
            }
        for (int i = 0; i < 16; i++) s[i] = t[i] ^ rk_[16 * r + i];
    }
    std::memcpy(out, s, 16);
}

void Aes128::decrypt_block(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk_[160 + i];
    for (int r = 9; r >= 0; r--) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[(i + 4 * (i % 4)) % 16] = INV[s[i]];  // InvShiftRows + InvSubBytes
        for (int i = 0; i < 16; i++) t[i] ^= rk_[16 * r + i];
        if (r > 0)
            for (int c = 0; c < 4; c++) {
                uint8_t* col = t + 4 * c;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = mul(a0, 14) ^ mul(a1, 11) ^ mul(a2, 13) ^ mul(a3, 9);
                col[1] = mul(a0, 9) ^ mul(a1, 14) ^ mul(a2, 11) ^ mul(a3, 13);
                col[2] = mul(a0, 13) ^ mul(a1, 9) ^ mul(a2, 14) ^ mul(a3, 11);
                col[3] = mul(a0, 11) ^ mul(a1, 13) ^ mul(a2, 9) ^ mul(a3, 14);
            }
        std::memcpy(s, t, 16);
    }
    std::memcpy(out, s, 16);
}

void Aes128::ecb_decrypt(uint8_t* data, size_t n) const {
    for (size_t i = 0; i + 16 <= n; i += 16) decrypt_block(data + i, data + i);
}

bool cpu_has_aesni() {
#ifdef B3S_X86
    static const bool has = [] {
        if (const char* e = std::getenv("B3SETUP_NO_AESNI"); e && *e == '1') return false;  // test the fallback
        unsigned a, b, c, d;
        return __get_cpuid(1, &a, &b, &c, &d) && (c & (1u << 25)) && (c & (1u << 19));  // AES, SSE4.1
    }();
    return has;
#else
    return false;
#endif
}

namespace {
inline void counter_block(const uint8_t iv_hi[8], uint64_t idx, uint8_t out[16]) {
    std::memcpy(out, iv_hi, 8);
    for (int i = 0; i < 8; i++) out[8 + i] = (uint8_t)(idx >> (56 - 8 * i));
}

#ifdef B3S_X86
__attribute__((target("aes,sse4.1"))) void ctr_aesni(const uint8_t* rk8, const uint8_t iv_hi[8], uint64_t idx,
                                                      uint8_t* data, size_t blocks) {
    __m128i rk[11];
    for (int i = 0; i < 11; i++) rk[i] = _mm_load_si128((const __m128i*)(rk8 + 16 * i));
    uint64_t hi;
    std::memcpy(&hi, iv_hi, 8);  // bytes 0..7 of the counter block, as stored
    size_t i = 0;
    for (; i + 8 <= blocks; i += 8) {
        __m128i x[8];
        for (int k = 0; k < 8; k++)  // counter block = iv_hi || big-endian block index
            x[k] = _mm_xor_si128(_mm_set_epi64x((int64_t)__builtin_bswap64(idx + i + k), (int64_t)hi), rk[0]);
        for (int r = 1; r < 10; r++)
            for (int k = 0; k < 8; k++) x[k] = _mm_aesenc_si128(x[k], rk[r]);
        for (int k = 0; k < 8; k++) {
            x[k] = _mm_aesenclast_si128(x[k], rk[10]);
            __m128i* p = (__m128i*)(data + 16 * (i + k));
            _mm_storeu_si128(p, _mm_xor_si128(_mm_loadu_si128(p), x[k]));
        }
    }
    for (; i < blocks; i++) {
        uint8_t cb[16];
        counter_block(iv_hi, idx + i, cb);
        __m128i x = _mm_xor_si128(_mm_loadu_si128((const __m128i*)cb), rk[0]);
        for (int r = 1; r < 10; r++) x = _mm_aesenc_si128(x, rk[r]);
        x = _mm_aesenclast_si128(x, rk[10]);
        __m128i* p = (__m128i*)(data + 16 * i);
        _mm_storeu_si128(p, _mm_xor_si128(_mm_loadu_si128(p), x));
    }
}
#endif
}  // namespace

void Aes128::ctr_xor(const uint8_t iv_hi[8], uint64_t block_index, uint8_t* data, size_t n) const {
    size_t blocks = n / 16;
#ifdef B3S_X86
    if (cpu_has_aesni()) ctr_aesni(rk_, iv_hi, block_index, data, blocks);
    else
#endif
        for (size_t i = 0; i < blocks; i++) {
            uint8_t cb[16], ks[16];
            counter_block(iv_hi, block_index + i, cb);
            encrypt_block(cb, ks);
            for (int k = 0; k < 16; k++) data[16 * i + k] ^= ks[k];
        }
    if (n % 16) {
        uint8_t cb[16], ks[16];
        counter_block(iv_hi, block_index + blocks, cb);
        encrypt_block(cb, ks);
        for (size_t k = 0; k < n % 16; k++) data[16 * blocks + k] ^= ks[k];
    }
}

void xts_decrypt_nintendo(const uint8_t key[32], uint8_t* data, size_t n, uint64_t first_sector, size_t sector_size) {
    Aes128 k1(key), k2(key + 16);
    for (size_t off = 0, sector = first_sector; off + sector_size <= n; off += sector_size, sector++) {
        uint8_t t[16] = {0};
        for (int i = 0; i < 8; i++) t[15 - i] = (uint8_t)(sector >> (8 * i));
        k2.encrypt_block(t, t);
        for (size_t b = 0; b < sector_size; b += 16) {
            uint8_t* p = data + off + b;
            for (int i = 0; i < 16; i++) p[i] ^= t[i];
            k1.decrypt_block(p, p);
            for (int i = 0; i < 16; i++) p[i] ^= t[i];
            // multiply the tweak by x in GF(2^128), little-endian byte order
            uint8_t carry = t[15] >> 7;
            for (int i = 15; i > 0; i--) t[i] = (uint8_t)((t[i] << 1) | (t[i - 1] >> 7));
            t[0] = (uint8_t)((t[0] << 1) ^ (carry ? 0x87 : 0));
        }
    }
}

}  // namespace b3s
