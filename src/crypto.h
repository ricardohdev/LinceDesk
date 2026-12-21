#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

namespace crypto {

class Sha256 {
public:
    Sha256() { init(); }
    void init();
    void update(const void* data, size_t len);
    void final(uint8_t out[32]);

private:
    void transform(const uint8_t block[64]);
    uint32_t h_[8];
    uint64_t total_;
    uint8_t buf_[64];
    size_t bufLen_;
};

void sha256(const void* data, size_t len, uint8_t out[32]);

class HmacSha256 {
public:
    void init(const void* key, size_t keyLen);
    void update(const void* data, size_t len);
    void final(uint8_t out[32]);

private:
    Sha256 inner_;
    Sha256 outer_;
};

void hmacSha256(const void* key, size_t keyLen, const void* data, size_t dataLen, uint8_t out[32]);
void pbkdf2HmacSha256(const void* password, size_t pwLen, const void* salt, size_t saltLen,
                      uint32_t iterations, uint8_t* out, size_t outLen);
void chacha20Xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                 const uint8_t* in, uint8_t* out, size_t len);
bool randomBytes(void* out, size_t len);
bool constantTimeEqual(const void* a, const void* b, size_t len);

} // namespace crypto
