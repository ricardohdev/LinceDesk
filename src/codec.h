#pragma once
#include <cstdint>
#include <cstddef>

// LZ4 block compressor/decompressor (standard block format) used for screen tiles.
size_t lz4Compress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap);
size_t lz4Decompress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap);
size_t lz4MaxCompressedSize(size_t srcLen);

// dst[i] ^= src[i]
void xorBytes(uint8_t* dst, const uint8_t* src, size_t n);

// 64-bit hash of a rectangular tile inside a top-down 32bpp BGRA surface.
uint64_t hashTile(const uint8_t* base, int stride, int tileW, int tileH);
