#include "crypto.h"
#include <windows.h>
#include <bcrypt.h>
#include <cstring>
#include <cstdio>

namespace crypto {

static inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static inline uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

void Sha256::init() {
    h_[0] = 0x6a09e667; h_[1] = 0xbb67ae85; h_[2] = 0x3c6ef372; h_[3] = 0xa54ff53a;
    h_[4] = 0x510e527f; h_[5] = 0x9b05688c; h_[6] = 0x1f83d9ab; h_[7] = 0x5be0cd19;
    total_ = 0; bufLen_ = 0;
}

void Sha256::transform(const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(block[i*4]) << 24) | (uint32_t(block[i*4+1]) << 16) |
               (uint32_t(block[i*4+2]) << 8) | uint32_t(block[i*4+3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h_[0], b=h_[1], c=h_[2], d=h_[3], e=h_[4], f=h_[5], g=h_[6], h=h_[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0]+=a; h_[1]+=b; h_[2]+=c; h_[3]+=d; h_[4]+=e; h_[5]+=f; h_[6]+=g; h_[7]+=h;
}

void Sha256::update(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total_ += len;
    if (bufLen_ > 0) {
        size_t take = 64 - bufLen_;
        if (take > len) take = len;
        memcpy(buf_ + bufLen_, p, take);
        bufLen_ += take; p += take; len -= take;
        if (bufLen_ == 64) { transform(buf_); bufLen_ = 0; }
    }
    while (len >= 64) { transform(p); p += 64; len -= 64; }
    if (len > 0) { memcpy(buf_, p, len); bufLen_ = len; }
}

void Sha256::final(uint8_t out[32]) {
    uint64_t bits = total_ * 8;
    uint8_t pad = 0x80;
    update(&pad, 1);
    uint8_t zero = 0;
    while (bufLen_ != 56) update(&zero, 1);
    uint8_t lenBe[8];
    for (int i = 0; i < 8; ++i) lenBe[i] = uint8_t(bits >> (56 - i*8));
    update(lenBe, 8);
    for (int i = 0; i < 8; ++i) {
        out[i*4]   = uint8_t(h_[i] >> 24);
        out[i*4+1] = uint8_t(h_[i] >> 16);
        out[i*4+2] = uint8_t(h_[i] >> 8);
        out[i*4+3] = uint8_t(h_[i]);
    }
}

void sha256(const void* data, size_t len, uint8_t out[32]) {
    Sha256 s; s.update(data, len); s.final(out);
}

void HmacSha256::init(const void* key, size_t keyLen) {
    uint8_t k[64] = {0};
    if (keyLen > 64) sha256(key, keyLen, k);
    else if (keyLen) memcpy(k, key, keyLen);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    inner_.init(); inner_.update(ipad, 64);
    outer_.init(); outer_.update(opad, 64);
}

void HmacSha256::update(const void* data, size_t len) { inner_.update(data, len); }

void HmacSha256::final(uint8_t out[32]) {
    uint8_t ih[32];
    inner_.final(ih);
    Sha256 o = outer_;
    o.update(ih, 32);
    o.final(out);
}

void hmacSha256(const void* key, size_t keyLen, const void* data, size_t dataLen, uint8_t out[32]) {
    HmacSha256 h; h.init(key, keyLen); h.update(data, dataLen); h.final(out);
}

void pbkdf2HmacSha256(const void* password, size_t pwLen, const void* salt, size_t saltLen,
                      uint32_t iterations, uint8_t* out, size_t outLen) {
    HmacSha256 base;
    base.init(password, pwLen);
    uint32_t blockIndex = 1;
    size_t produced = 0;
    while (produced < outLen) {
        HmacSha256 h = base;
        h.update(salt, saltLen);
        uint8_t idx[4] = { uint8_t(blockIndex >> 24), uint8_t(blockIndex >> 16),
                           uint8_t(blockIndex >> 8), uint8_t(blockIndex) };
        h.update(idx, 4);
        uint8_t u[32], t[32];
        h.final(u);
        memcpy(t, u, 32);
        for (uint32_t i = 1; i < iterations; ++i) {
            HmacSha256 hi = base;
            hi.update(u, 32);
            hi.final(u);
            for (int j = 0; j < 32; ++j) t[j] ^= u[j];
        }
        size_t take = outLen - produced;
        if (take > 32) take = 32;
        memcpy(out + produced, t, take);
        produced += take;
        ++blockIndex;
    }
}

static inline uint32_t load32le(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static inline void store32le(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

static inline void qr(uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    a += b; d ^= a; d = rotl32(d, 16);
    c += d; b ^= c; b = rotl32(b, 12);
    a += b; d ^= a; d = rotl32(d, 8);
    c += d; b ^= c; b = rotl32(b, 7);
}

static void chacha20Block(const uint32_t state[16], uint8_t out[64]) {
    uint32_t x[16];
    memcpy(x, state, sizeof(x));
    for (int i = 0; i < 10; ++i) {
        qr(x[0], x[4], x[8],  x[12]);
        qr(x[1], x[5], x[9],  x[13]);
        qr(x[2], x[6], x[10], x[14]);
        qr(x[3], x[7], x[11], x[15]);
        qr(x[0], x[5], x[10], x[15]);
        qr(x[1], x[6], x[11], x[12]);
        qr(x[2], x[7], x[8],  x[13]);
        qr(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; ++i) store32le(out + i*4, x[i] + state[i]);
}

void chacha20Xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                 const uint8_t* in, uint8_t* out, size_t len) {
    uint32_t state[16];
    state[0] = 0x61707865; state[1] = 0x3320646e; state[2] = 0x79622d32; state[3] = 0x6b206574;
    for (int i = 0; i < 8; ++i) state[4 + i] = load32le(key + i*4);
    state[12] = counter;
    for (int i = 0; i < 3; ++i) state[13 + i] = load32le(nonce + i*4);
    uint8_t ks[64];
    size_t off = 0;
    while (off < len) {
        chacha20Block(state, ks);
        ++state[12];
        size_t n = len - off;
        if (n > 64) n = 64;
        for (size_t i = 0; i < n; ++i) out[off + i] = in[off + i] ^ ks[i];
        off += n;
    }
}

bool randomBytes(void* out, size_t len) {
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(len),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool constantTimeEqual(const void* a, const void* b, size_t len) {
    const uint8_t* pa = static_cast<const uint8_t*>(a);
    const uint8_t* pb = static_cast<const uint8_t*>(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= pa[i] ^ pb[i];
    return diff == 0;
}

} // namespace crypto
