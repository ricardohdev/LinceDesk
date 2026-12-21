#include "scaler.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define LINCEDESK_X86_SIMD 1
#endif

namespace {
constexpr uint32_t kOne = 32768u; // 15-bit fixed point; weights <= 32768 fit in uint16

struct RawTaps {
    int first = 0;
    std::vector<std::pair<int, uint32_t>> w;
};

int pickThreads(int workPixels) {
    if (workPixels < 120000) return 1;
    unsigned hc = std::thread::hardware_concurrency();
    if (hc == 0) hc = 2;
    return int(std::min<unsigned>(4u, hc));
}

template <typename Fn>
void runRows(int totalRows, int threads, Fn&& fn) {
    if (threads <= 1) { fn(0, totalRows); return; }
    std::vector<std::thread> pool;
    pool.reserve(size_t(threads - 1));
    int chunk = (totalRows + threads - 1) / threads;
    for (int t = 1; t < threads; ++t) {
        int a = std::min(totalRows, t * chunk), b = std::min(totalRows, (t + 1) * chunk);
        if (a >= b) continue;
        pool.emplace_back([&fn, a, b] { fn(a, b); });
    }
    fn(0, std::min(totalRows, chunk));
    for (auto& th : pool) th.join();
}

// ---------------- Portable scalar kernels (weights layout: weights[tap * dstDim + index]) ----------------

template <int TAPS>
void hKernelScalar(const uint8_t* src, int sw, int y0, int y1, uint8_t* tmp, int dw, const int* base, const uint16_t* weights) {
    const size_t sstride = size_t(sw) * 4, dstride = size_t(dw) * 4;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* srow = src + size_t(y) * sstride;
        uint8_t* drow = tmp + size_t(y) * dstride;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p = srow + size_t(base[x]) * 4;
            uint32_t b = 0, g = 0, r = 0;
            for (int t = 0; t < TAPS; ++t) {
                uint32_t wt = weights[size_t(t) * dw + x];
                b += uint32_t(p[t * 4 + 0]) * wt;
                g += uint32_t(p[t * 4 + 1]) * wt;
                r += uint32_t(p[t * 4 + 2]) * wt;
            }
            uint8_t* d = drow + size_t(x) * 4;
            d[0] = uint8_t((b + 16384u) >> 15);
            d[1] = uint8_t((g + 16384u) >> 15);
            d[2] = uint8_t((r + 16384u) >> 15);
            d[3] = 255;
        }
    }
}

void hKernelGeneric(const uint8_t* src, int sw, int y0, int y1, uint8_t* tmp, int dw, const int* base, const uint16_t* weights, int taps) {
    const size_t sstride = size_t(sw) * 4, dstride = size_t(dw) * 4;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* srow = src + size_t(y) * sstride;
        uint8_t* drow = tmp + size_t(y) * dstride;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p = srow + size_t(base[x]) * 4;
            uint32_t b = 0, g = 0, r = 0;
            for (int t = 0; t < taps; ++t) {
                uint32_t wt = weights[size_t(t) * dw + x];
                b += uint32_t(p[t * 4 + 0]) * wt;
                g += uint32_t(p[t * 4 + 1]) * wt;
                r += uint32_t(p[t * 4 + 2]) * wt;
            }
            uint8_t* d = drow + size_t(x) * 4;
            d[0] = uint8_t((b + 16384u) >> 15);
            d[1] = uint8_t((g + 16384u) >> 15);
            d[2] = uint8_t((r + 16384u) >> 15);
            d[3] = 255;
        }
    }
}

template <int TAPS>
void vKernelScalar(const uint8_t* tmp, int dw, int wstride, int y0, int y1, uint8_t* dst, const int* base, const uint16_t* weights) {
    const size_t rowBytes = size_t(dw) * 4;
    for (int y = y0; y < y1; ++y) {
        const int b0 = base[y];
        uint32_t ws[TAPS];
        for (int t = 0; t < TAPS; ++t) ws[t] = weights[size_t(t) * wstride + y];
        uint8_t* drow = dst + size_t(y) * rowBytes;
        for (int x = 0; x < dw; ++x) {
            const size_t off = size_t(x) * 4;
            uint32_t b = 0, g = 0, r = 0;
            for (int t = 0; t < TAPS; ++t) {
                const uint8_t* p = tmp + size_t(b0 + t) * rowBytes + off;
                b += uint32_t(p[0]) * ws[t];
                g += uint32_t(p[1]) * ws[t];
                r += uint32_t(p[2]) * ws[t];
            }
            uint8_t* d = drow + off;
            d[0] = uint8_t((b + 16384u) >> 15);
            d[1] = uint8_t((g + 16384u) >> 15);
            d[2] = uint8_t((r + 16384u) >> 15);
            d[3] = 255;
        }
    }
}

void vKernelGeneric(const uint8_t* tmp, int dw, int wstride, int y0, int y1, uint8_t* dst, const int* base, const uint16_t* weights, int taps) {
    const size_t rowBytes = size_t(dw) * 4;
    for (int y = y0; y < y1; ++y) {
        const int b0 = base[y];
        uint32_t ws[16];
        for (int t = 0; t < taps && t < 16; ++t) ws[t] = weights[size_t(t) * wstride + y];
        uint8_t* drow = dst + size_t(y) * rowBytes;
        for (int x = 0; x < dw; ++x) {
            const size_t off = size_t(x) * 4;
            uint32_t b = 0, g = 0, r = 0;
            for (int t = 0; t < taps; ++t) {
                const uint8_t* p = tmp + size_t(b0 + t) * rowBytes + off;
                b += uint32_t(p[0]) * ws[t];
                g += uint32_t(p[1]) * ws[t];
                r += uint32_t(p[2]) * ws[t];
            }
            uint8_t* d = drow + off;
            d[0] = uint8_t((b + 16384u) >> 15);
            d[1] = uint8_t((g + 16384u) >> 15);
            d[2] = uint8_t((r + 16384u) >> 15);
            d[3] = 255;
        }
    }
}

#ifdef LINCEDESK_X86_SIMD
bool haveSse41() {
    static const bool v = __builtin_cpu_supports("sse4.1") != 0;
    return v;
}
bool haveAvx2() {
    static const bool v = __builtin_cpu_supports("avx2") != 0;
    return v;
}

// ---------------- SSE4.1 kernels ----------------

template <int TAPS>
__attribute__((target("sse4.1")))
void hKernelSse(const uint8_t* src, int sw, int y0, int y1, uint8_t* tmp, int dw, const int* base, const uint16_t* weights) {
    const size_t sstride = size_t(sw) * 4, dstride = size_t(dw) * 4;
    const __m128i round = _mm_set1_epi32(16384);
    for (int y = y0; y < y1; ++y) {
        const uint8_t* srow = src + size_t(y) * sstride;
        uint8_t* drow = tmp + size_t(y) * dstride;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p = srow + size_t(base[x]) * 4;
            __m128i acc = _mm_setzero_si128();
            for (int t = 0; t < TAPS; ++t) {
                int raw;
                memcpy(&raw, p + t * 4, 4);
                __m128i px = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(raw));
                acc = _mm_add_epi32(acc, _mm_mullo_epi32(px, _mm_set1_epi32(int(weights[size_t(t) * dw + x]))));
            }
            acc = _mm_srli_epi32(_mm_add_epi32(acc, round), 15);
            __m128i packed = _mm_packus_epi32(acc, acc);
            packed = _mm_packus_epi16(packed, packed);
            uint32_t out = uint32_t(_mm_cvtsi128_si32(packed)) | 0xFF000000u;
            memcpy(drow + size_t(x) * 4, &out, 4);
        }
    }
}

template <int TAPS>
__attribute__((target("sse4.1")))
void vKernelSse(const uint8_t* tmp, int dw, int wstride, int y0, int y1, uint8_t* dst, const int* base, const uint16_t* weights) {
    const size_t rowBytes = size_t(dw) * 4;
    const __m128i round = _mm_set1_epi32(16384);
    for (int y = y0; y < y1; ++y) {
        const uint8_t* rows[TAPS];
        int ws[TAPS];
        const int b0 = base[y];
        for (int t = 0; t < TAPS; ++t) { rows[t] = tmp + size_t(b0 + t) * rowBytes; ws[t] = int(weights[size_t(t) * wstride + y]); }
        uint8_t* drow = dst + size_t(y) * rowBytes;
        for (int x = 0; x < dw; ++x) {
            const size_t off = size_t(x) * 4;
            __m128i acc = _mm_setzero_si128();
            for (int t = 0; t < TAPS; ++t) {
                int raw;
                memcpy(&raw, rows[t] + off, 4);
                __m128i px = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(raw));
                acc = _mm_add_epi32(acc, _mm_mullo_epi32(px, _mm_set1_epi32(ws[t])));
            }
            acc = _mm_srli_epi32(_mm_add_epi32(acc, round), 15);
            __m128i packed = _mm_packus_epi32(acc, acc);
            packed = _mm_packus_epi16(packed, packed);
            uint32_t out = uint32_t(_mm_cvtsi128_si32(packed)) | 0xFF000000u;
            memcpy(drow + off, &out, 4);
        }
    }
}

// ---------------- AVX2 kernels (8 pixels per iteration) ----------------

__attribute__((target("avx2")))
static inline void store8Bgra(uint8_t* dst, __m256i accB, __m256i accG, __m256i accR) {
    const __m256i round = _mm256_set1_epi32(16384);
    accB = _mm256_srli_epi32(_mm256_add_epi32(accB, round), 15);
    accG = _mm256_srli_epi32(_mm256_add_epi32(accG, round), 15);
    accR = _mm256_srli_epi32(_mm256_add_epi32(accR, round), 15);
    alignas(32) uint32_t b[8], g[8], r[8];
    _mm256_store_si256(reinterpret_cast<__m256i*>(b), accB);
    _mm256_store_si256(reinterpret_cast<__m256i*>(g), accG);
    _mm256_store_si256(reinterpret_cast<__m256i*>(r), accR);
    for (int i = 0; i < 8; ++i) {
        uint32_t out = (b[i] & 0xFFu) | ((g[i] & 0xFFu) << 8) | ((r[i] & 0xFFu) << 16) | 0xFF000000u;
        memcpy(dst + size_t(i) * 4, &out, 4);
    }
}

template <int TAPS>
__attribute__((target("avx2")))
void hKernelAvx2(const uint8_t* src, int sw, int y0, int y1, uint8_t* tmp, int dw, const int* base, const uint16_t* weights) {
    const size_t sstride = size_t(sw) * 4, dstride = size_t(dw) * 4;
    const __m256i mask = _mm256_set1_epi32(0xFF);
    const int vecEnd = dw & ~7;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* srow = src + size_t(y) * sstride;
        uint8_t* drow = tmp + size_t(y) * dstride;
        int x = 0;
        for (; x < vecEnd; x += 8) {
            __m256i idx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(base + x));
            __m256i accB = _mm256_setzero_si256(), accG = _mm256_setzero_si256(), accR = _mm256_setzero_si256();
            for (int t = 0; t < TAPS; ++t) {
                const int* p = reinterpret_cast<const int*>(srow + t * 4);
                __m256i raw = _mm256_i32gather_epi32(p, idx, 4);
                __m256i wv = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(weights + size_t(t) * dw + x)));
                __m256i b = _mm256_and_si256(raw, mask);
                __m256i g = _mm256_and_si256(_mm256_srli_epi32(raw, 8), mask);
                __m256i r = _mm256_and_si256(_mm256_srli_epi32(raw, 16), mask);
                accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(b, wv));
                accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(g, wv));
                accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(r, wv));
            }
            store8Bgra(drow + size_t(x) * 4, accB, accG, accR);
        }
        // Tail pixels (fewer than 8).
        const __m128i round = _mm_set1_epi32(16384);
        for (; x < dw; ++x) {
            const uint8_t* p = srow + size_t(base[x]) * 4;
            __m128i acc = _mm_setzero_si128();
            for (int t = 0; t < TAPS; ++t) {
                int raw;
                memcpy(&raw, p + t * 4, 4);
                __m128i px = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(raw));
                acc = _mm_add_epi32(acc, _mm_mullo_epi32(px, _mm_set1_epi32(int(weights[size_t(t) * dw + x]))));
            }
            acc = _mm_srli_epi32(_mm_add_epi32(acc, round), 15);
            __m128i packed = _mm_packus_epi16(_mm_packus_epi32(acc, acc), _mm_packus_epi32(acc, acc));
            uint32_t out = uint32_t(_mm_cvtsi128_si32(packed)) | 0xFF000000u;
            memcpy(drow + size_t(x) * 4, &out, 4);
        }
    }
}

template <int TAPS>
__attribute__((target("avx2")))
void vKernelAvx2(const uint8_t* tmp, int dw, int wstride, int y0, int y1, uint8_t* dst, const int* base, const uint16_t* weights) {
    const size_t rowBytes = size_t(dw) * 4;
    const __m256i mask = _mm256_set1_epi32(0xFF);
    const int vecEnd = dw & ~7;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* rows[TAPS];
        int ws[TAPS];
        const int b0 = base[y];
        for (int t = 0; t < TAPS; ++t) { rows[t] = tmp + size_t(b0 + t) * rowBytes; ws[t] = int(weights[size_t(t) * wstride + y]); }
        uint8_t* drow = dst + size_t(y) * rowBytes;
        int x = 0;
        for (; x < vecEnd; x += 8) {
            __m256i accB = _mm256_setzero_si256(), accG = _mm256_setzero_si256(), accR = _mm256_setzero_si256();
            for (int t = 0; t < TAPS; ++t) {
                __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rows[t] + size_t(x) * 4));
                __m256i wv = _mm256_set1_epi32(ws[t]);
                __m256i b = _mm256_and_si256(raw, mask);
                __m256i g = _mm256_and_si256(_mm256_srli_epi32(raw, 8), mask);
                __m256i r = _mm256_and_si256(_mm256_srli_epi32(raw, 16), mask);
                accB = _mm256_add_epi32(accB, _mm256_mullo_epi32(b, wv));
                accG = _mm256_add_epi32(accG, _mm256_mullo_epi32(g, wv));
                accR = _mm256_add_epi32(accR, _mm256_mullo_epi32(r, wv));
            }
            store8Bgra(drow + size_t(x) * 4, accB, accG, accR);
        }
        const __m128i round = _mm_set1_epi32(16384);
        for (; x < dw; ++x) {
            const size_t off = size_t(x) * 4;
            __m128i acc = _mm_setzero_si128();
            for (int t = 0; t < TAPS; ++t) {
                int raw;
                memcpy(&raw, rows[t] + off, 4);
                __m128i px = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(raw));
                acc = _mm_add_epi32(acc, _mm_mullo_epi32(px, _mm_set1_epi32(ws[t])));
            }
            acc = _mm_srli_epi32(_mm_add_epi32(acc, round), 15);
            __m128i packed = _mm_packus_epi16(_mm_packus_epi32(acc, acc), _mm_packus_epi32(acc, acc));
            uint32_t out = uint32_t(_mm_cvtsi128_si32(packed)) | 0xFF000000u;
            memcpy(drow + off, &out, 4);
        }
    }
}
#endif // LINCEDESK_X86_SIMD

} // namespace

void FastScaler::prepareAxis(Axis& a, int srcDim, int dstDim) {
    if (a.srcDim == srcDim && a.dstDim == dstDim) return;
    a.srcDim = srcDim; a.dstDim = dstDim;
    a.identity = (srcDim == dstDim);
    a.taps = 0;
    a.base.clear();
    a.weights.clear();
    if (a.identity) return;
    if (srcDim == 1) {
        a.taps = 1;
        a.base.assign(dstDim, 0);
        a.weights.assign(size_t(dstDim), uint16_t(kOne));
        return;
    }

    std::vector<RawTaps> raw(dstDim);
    int maxTaps = 0;
    if (srcDim > dstDim) {
        // Area averaging: destination pixel d covers [d*src, (d+1)*src) in units of 1/dst.
        for (int d = 0; d < dstDim; ++d) {
            int64_t spanL = int64_t(d) * srcDim;
            int64_t spanR = int64_t(d + 1) * srcDim;
            int i0 = std::clamp(int(spanL / dstDim), 0, srcDim - 1);
            int i1 = std::clamp(int((spanR + dstDim - 1) / dstDim) - 1, i0, srcDim - 1);
            uint32_t sum = 0;
            raw[d].first = i0;
            for (int i = i0; i <= i1; ++i) {
                int64_t l = std::max(spanL, int64_t(i) * dstDim);
                int64_t r = std::min(spanR, int64_t(i + 1) * dstDim);
                int64_t overlap = std::max<int64_t>(0, r - l);
                uint32_t w = uint32_t((overlap * kOne + srcDim / 2) / srcDim);
                raw[d].w.push_back({ i, w });
                sum += w;
            }
            if (!raw[d].w.empty()) {
                if (sum < kOne) raw[d].w.front().second += (kOne - sum);
                else if (sum > kOne) raw[d].w.front().second -= std::min(raw[d].w.front().second, sum - kOne);
            }
            maxTaps = std::max(maxTaps, int(raw[d].w.size()));
        }
    } else {
        // Bilinear for upscaling.
        for (int d = 0; d < dstDim; ++d) {
            double c = (double(d) + 0.5) * double(srcDim) / double(dstDim) - 0.5;
            if (c < 0.0) c = 0.0;
            int i0 = int(std::floor(c));
            double f = c - double(i0);
            if (i0 >= srcDim - 1) { i0 = srcDim - 1; f = 0.0; }
            uint32_t w0 = uint32_t(std::lround((1.0 - f) * double(kOne)));
            uint32_t w1 = kOne - w0;
            raw[d].first = i0;
            raw[d].w.push_back({ i0, w0 });
            if (i0 + 1 < srcDim) raw[d].w.push_back({ i0 + 1, w1 });
            else raw[d].w.front().second = kOne;
            maxTaps = std::max(maxTaps, int(raw[d].w.size()));
        }
    }
    maxTaps = std::clamp(maxTaps, 1, 16);
    a.taps = maxTaps;
    a.base.resize(dstDim);
    std::vector<uint16_t> pad(size_t(dstDim) * size_t(maxTaps), 0);
    for (int d = 0; d < dstDim; ++d) {
        int first = raw[d].first;
        int base = first;
        if (base + maxTaps > srcDim) base = std::max(0, srcDim - maxTaps);
        a.base[d] = base;
        for (auto& pr : raw[d].w) {
            int idx = pr.first - base;
            if (idx >= 0 && idx < maxTaps) pad[size_t(d) * maxTaps + idx] = uint16_t(pr.second);
        }
    }
    // Transpose to weights[tap * dstDim + d] so SIMD kernels load 8 contiguous weights per tap.
    a.weights.assign(size_t(dstDim) * size_t(maxTaps), 0);
    for (int d = 0; d < dstDim; ++d) {
        for (int t = 0; t < maxTaps; ++t) {
            a.weights[size_t(t) * dstDim + d] = pad[size_t(d) * maxTaps + t];
        }
    }
}

void FastScaler::resize(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || !src || !dst) return;
    if (sw == dw && sh == dh) { memcpy(dst, src, size_t(sw) * sh * 4); return; }
    prepareAxis(ax_, sw, dw);
    prepareAxis(ay_, sh, dh);

    const size_t dstRowBytes = size_t(dw) * 4;
    const uint8_t* hOut = src;
    size_t hRowBytes = size_t(sw) * 4;
    if (!ax_.identity) {
        const size_t tmpSize = size_t(dw) * size_t(sh) * 4;
        if (tmp_.size() < tmpSize) tmp_.resize(tmpSize);
        uint8_t* tmp = tmp_.data();
        const int threads = pickThreads(dw * sh);
        const int taps = ax_.taps;
        const int* base = ax_.base.data();
        const uint16_t* wts = ax_.weights.data();
        auto work = [&](int y0, int y1) {
#ifdef LINCEDESK_X86_SIMD
            if (haveAvx2()) {
                switch (taps) {
                    case 2: hKernelAvx2<2>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    case 3: hKernelAvx2<3>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    case 4: hKernelAvx2<4>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    default: break;
                }
            }
            if (haveSse41()) {
                switch (taps) {
                    case 2: hKernelSse<2>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    case 3: hKernelSse<3>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    case 4: hKernelSse<4>(src, sw, y0, y1, tmp, dw, base, wts); return;
                    default: break;
                }
            }
#endif
            switch (taps) {
                case 1: hKernelScalar<1>(src, sw, y0, y1, tmp, dw, base, wts); break;
                case 2: hKernelScalar<2>(src, sw, y0, y1, tmp, dw, base, wts); break;
                case 3: hKernelScalar<3>(src, sw, y0, y1, tmp, dw, base, wts); break;
                case 4: hKernelScalar<4>(src, sw, y0, y1, tmp, dw, base, wts); break;
                default: hKernelGeneric(src, sw, y0, y1, tmp, dw, base, wts, taps); break;
            }
        };
        runRows(sh, threads, work);
        hOut = tmp;
        hRowBytes = dstRowBytes;
    }

    if (ay_.identity) {
        for (int y = 0; y < dh; ++y) memcpy(dst + size_t(y) * dstRowBytes, hOut + size_t(y) * hRowBytes, dstRowBytes);
        return;
    }
    if (hRowBytes != dstRowBytes) return; // defensive: cannot happen (different widths imply horizontal non-identity)

    const int threads = pickThreads(dw * dh);
    const int taps = ay_.taps;
    const int* base = ay_.base.data();
    const uint16_t* wts = ay_.weights.data();
    auto work = [&](int y0, int y1) {
#ifdef LINCEDESK_X86_SIMD
        if (haveAvx2()) {
            switch (taps) {
                case 2: vKernelAvx2<2>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                case 3: vKernelAvx2<3>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                case 4: vKernelAvx2<4>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                default: break;
            }
        }
        if (haveSse41()) {
            switch (taps) {
                case 2: vKernelSse<2>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                case 3: vKernelSse<3>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                case 4: vKernelSse<4>(hOut, dw, dh, y0, y1, dst, base, wts); return;
                default: break;
            }
        }
#endif
        switch (taps) {
            case 1: vKernelScalar<1>(hOut, dw, dh, y0, y1, dst, base, wts); break;
            case 2: vKernelScalar<2>(hOut, dw, dh, y0, y1, dst, base, wts); break;
            case 3: vKernelScalar<3>(hOut, dw, dh, y0, y1, dst, base, wts); break;
            case 4: vKernelScalar<4>(hOut, dw, dh, y0, y1, dst, base, wts); break;
            default: vKernelGeneric(hOut, dw, dh, y0, y1, dst, base, wts, taps); break;
        }
    };
    runRows(dh, threads, work);
}
