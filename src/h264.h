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
    // The same in two steps: convert() copies the picture into nv12 and may run on another thread while the previous
    // picture is being encoded; encodeNv12() then takes it.
    void convert(const uint8_t* bgra, int stride, std::vector<uint8_t>& nv12) const;
    bool encodeNv12(const std::vector<uint8_t>& nv12, bool forceKey, std::vector<uint8_t>& out, bool& isKey);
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

    // Decodes one access unit. When a picture comes out, writes it to out and sets got: outW x outH BGRA (top-down)
    // or, with nv12, nv12Size(outW, outH) bytes: the Y plane followed by the UV plane, without padding.
    bool decode(const uint8_t* data, size_t len, int outW, int outH, uint8_t* out, bool& got, bool nv12 = false);

private:
    struct Impl;
    Impl* p_;
};

inline size_t nv12Size(int w, int h) { return size_t(w) * h + size_t((w + 1) / 2) * 2 * ((h + 1) / 2); }

// Color conversion helpers (exposed for tests).
void bgraToNv12(const uint8_t* src, int srcStride, int w, int h,
                uint8_t* y, int yPitch, uint8_t* uv, int uvPitch, int codedW, int codedH);
void nv12ToBgra(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch,
                int w, int h, uint8_t* dst, int dstStride);

} // namespace h264
