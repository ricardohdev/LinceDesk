#pragma once
#include <cstdint>
#include <string>
#include <vector>

// H.264 encode/decode through Windows Media Foundation transforms (MFT).
// Frames are 32bpp BGRA top-down; internally converted to NV12 (BT.601 full range on both ends).
namespace h264 {

// True when a Media Foundation H.264 decoder can be created on this machine.
bool decoderAvailable();

// Coded size: H.264 macroblocks are 16x16, so dimensions are padded up to a multiple of 16.
inline int alignCoded(int v) { return (v + 15) & ~15; }

class Encoder {
public:
    Encoder();
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    // Creates the encoder for a width x height source. Must be called on the thread that encodes.
    // allowHardware: use the video card if it passes a short check (correct image, no buffering, fast enough for fps);
    // otherwise, or after a failure, the CPU.
    bool init(int width, int height, int fps, int bitrateKbps, std::wstring& err, bool allowHardware = false);
    void shutdown();
    bool ready() const;
    bool hardware() const;
    int width() const;
    int height() const;
    int codedWidth() const;
    int codedHeight() const;
    const std::wstring& name() const;

    // Encodes one frame. out receives an Annex-B access unit (may be empty while the encoder buffers).
    bool encode(const uint8_t* bgra, int stride, bool forceKey, std::vector<uint8_t>& out, bool& isKey);
    bool setBitrate(int kbps);

private:
    bool configure(int width, int height, int fps, int bitrateKbps, std::wstring& err);
    bool selfTest();
    struct Impl;
    Impl* p_;
};

class Decoder {
public:
    Decoder();
    ~Decoder();
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    // Creates the decoder for a codedW x codedH stream. Must be called on the thread that decodes.
    bool init(int codedW, int codedH, std::wstring& err);
    void shutdown();
    bool ready() const;
    int codedWidth() const;
    int codedHeight() const;

    // Decodes one access unit. When a picture comes out, writes outW x outH BGRA (top-down) into bgra and sets got.
    bool decode(const uint8_t* data, size_t len, int outW, int outH, uint8_t* bgra, bool& got);

private:
    struct Impl;
    Impl* p_;
};

// Color conversion helpers (exposed for tests).
void bgraToNv12(const uint8_t* src, int srcStride, int w, int h,
                uint8_t* y, int yPitch, uint8_t* uv, int uvPitch, int codedW, int codedH);
void nv12ToBgra(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch,
                int w, int h, uint8_t* dst, int dstStride);

} // namespace h264
