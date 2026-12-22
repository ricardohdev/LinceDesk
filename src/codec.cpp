#include "codec.h"
#include <cstring>
#include <cstdint>

size_t lz4MaxCompressedSize(size_t srcLen) {
    return srcLen + srcLen / 255 + 32;
}

void xorBytes(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t a, b;
        memcpy(&a, dst + i, 8);
        memcpy(&b, src + i, 8);
        a ^= b;
        memcpy(dst + i, &a, 8);
    }
    for (; i < n; ++i) dst[i] ^= src[i];
}

static inline uint16_t rd16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}
static inline uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint32_t hash4(uint32_t seq, int bits) {
    return (seq * 2654435761u) >> (32 - bits);
}

size_t lz4Compress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap) {
    if (srcLen == 0) return 0;
    if (dstCap == 0) return 0;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dstCap;

    auto emitLen = [&](size_t len) -> bool {
        while (len >= 255) {
            if (op >= oend) return false;
            *op++ = 255;
            len -= 255;
        }
        if (op >= oend) return false;
        *op++ = uint8_t(len);
        return true;
    };

    if (srcLen < 13) {
        // Pure literals.
        size_t lit = srcLen;
        if (lit >= 15) {
            if (op >= oend) return 0;
            *op++ = 0xF0;
            if (!emitLen(lit - 15)) return 0;
        } else {
            if (op >= oend) return 0;
            *op++ = uint8_t(lit << 4);
        }
        if ((size_t)(oend - op) < lit) return 0;
        memcpy(op, src, lit);
        return size_t((op + lit) - dst);
    }

    const int HBITS = 13;
    const size_t HSIZE = size_t(1) << HBITS;
    int32_t table[HSIZE];
    memset(table, 0xFF, sizeof(table));

    const size_t mflimit = srcLen - 12;       // last allowed match start
    const size_t matchlimit = srcLen - 5;     // matches must stop 5 bytes before end
    size_t ip = 0;
    size_t anchor = 0;

    while (ip <= mflimit) {
        uint32_t seq = rd32(src + ip);
        uint32_t h = hash4(seq, HBITS);
        int32_t ref = table[h];
        table[h] = int32_t(ip);

        if (ref >= 0 && (size_t)ref < ip) {
            size_t r = size_t(ref);
            if (ip - r <= 65535 && rd32(src + r) == seq) {
                // Extend backwards.
                while (ip > anchor && r > 0 && src[ip - 1] == src[r - 1]) {
                    --ip; --r;
                }
                size_t ml = 4;
                while (ip + ml < matchlimit && src[ip + ml] == src[r + ml]) ++ml;

                size_t litLen = ip - anchor;
                uint8_t* token = op++;
                if (op > oend) return 0;
                if (litLen >= 15) {
                    *token = 0xF0;
                    if (!emitLen(litLen - 15)) return 0;
                } else {
                    *token = uint8_t(litLen << 4);
                }
                if ((size_t)(oend - op) < litLen + 2) return 0;
                if (litLen) memcpy(op, src + anchor, litLen);
                op += litLen;
                uint16_t offset = uint16_t(ip - r);
                *op++ = uint8_t(offset & 0xFF);
                *op++ = uint8_t(offset >> 8);

                size_t mlCode = ml - 4;
                if (mlCode >= 15) {
                    *token |= 0x0F;
                    if (!emitLen(mlCode - 15)) return 0;
                } else {
                    *token |= uint8_t(mlCode);
                }

                ip += ml;
                anchor = ip;
                // Index a position near the end of the match for future matches.
                if (ip >= 2 && ip - 2 <= mflimit) {
                    uint32_t s2 = rd32(src + ip - 2);
                    table[hash4(s2, HBITS)] = int32_t(ip - 2);
                }
                continue;
            }
        }
        ++ip;
    }

    // Last literals.
    size_t litLen = srcLen - anchor;
    if (op >= oend) return 0;
    uint8_t* token = op++;
    if (litLen >= 15) {
        *token = 0xF0;
        if (!emitLen(litLen - 15)) return 0;
    } else {
        *token = uint8_t(litLen << 4);
    }
    if ((size_t)(oend - op) < litLen) return 0;
    if (litLen) memcpy(op, src + anchor, litLen);
    op += litLen;
    return size_t(op - dst);
}

size_t lz4Decompress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap) {
    const uint8_t* ip = src;
    const uint8_t* const iend = src + srcLen;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dstCap;

    while (ip < iend) {
        uint8_t token = *ip++;
        size_t litLen = token >> 4;
        if (litLen == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                litLen += s;
            } while (s == 255);
        }
        if ((size_t)(iend - ip) < litLen) return 0;
        if ((size_t)(oend - op) < litLen) return 0;
        if (litLen) {
            memcpy(op, ip, litLen);
            ip += litLen;
            op += litLen;
        }
        if (ip == iend) break; // last sequence: literals only

        if (iend - ip < 2) return 0;
        uint16_t offset = rd16(ip);
        ip += 2;
        if (offset == 0) return 0;

        size_t ml = (token & 0x0F) + 4;
        if ((token & 0x0F) == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                ml += s;
            } while (s == 255);
        }
        if (offset > (size_t)(op - dst)) return 0;
        if ((size_t)(oend - op) < ml) return 0;
        uint8_t* match = op - offset;
        for (size_t i = 0; i < ml; ++i) op[i] = match[i];
        op += ml;
    }
    return size_t(op - dst);
}

uint64_t hashTile(const uint8_t* base, int stride, int tileW, int tileH) {
    const uint64_t K = 0x9E3779B185EBCA87ULL;
    uint64_t h = 0xC2B2AE3D27D4EB4FULL ^ (uint64_t(tileW) << 32) ^ uint64_t(tileH);
    const size_t rowBytes = size_t(tileW) * 4;
    for (int y = 0; y < tileH; ++y) {
        const uint8_t* p = base + size_t(y) * stride;
        size_t rem = rowBytes;
        while (rem >= 8) {
            uint64_t v;
            memcpy(&v, p, 8);
            h ^= v;
            h *= K;
            h = (h << 31) | (h >> 33);
            p += 8;
            rem -= 8;
        }
        while (rem--) {
            h ^= *p++;
            h *= 0x100000001B3ULL;
        }
    }
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= h >> 33;
    return h;
}
