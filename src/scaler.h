#pragma once
#include <cstdint>
#include <vector>

// Fast software BGRA scaler:
//  - downscale: separable area averaging (keeps 1px lines visible, no HALFTONE slowness)
//  - upscale:   separable bilinear interpolation
// Uses fixed tap kernels (2-4 taps specialized), 15-bit fixed point weights and up to 4 threads.
class FastScaler {
public:
    void resize(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh);

private:
    struct Axis {
        int srcDim = 0, dstDim = 0, taps = 0;
        bool identity = false;
        std::vector<int> base;       // dstDim
        std::vector<uint16_t> weights; // dstDim * taps (sum = 32768)
    };
    static void prepareAxis(Axis& a, int srcDim, int dstDim);
    Axis ax_, ay_;
    std::vector<uint8_t> tmp_;
};
