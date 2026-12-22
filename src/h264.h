#pragma once
#include <cstdint>
#include <string>
#include <vector>

// H.264 and H.265 encode/decode through Windows Media Foundation transforms (MFT).
// Frames are 32bpp BGRA top-down; internally converted to NV12 (BT.601 full range on both ends).
namespace h264 {

// H.265 needs a video card on both ends; H.264 also runs on the CPU.
enum class Codec { H264, HEVC };

// True when a Media Foundation H.264 decoder can be created on this machine.
bool decoderAvailable();

// Whether this machine can show H.265: it takes Microsoft's HEVC extension and a video card that decodes it.
enum class HevcSupport { Ok, NoExtension, NoHardware };
HevcSupport hevcDecodeSupport();
void setHevcSupportForTest(HevcSupport v);

// Looks for a key picture and for the stream headers (SPS) in an Annex-B access unit.
void inspectAccessUnit(Codec codec, const std::vector<uint8_t>& au, bool& hasKey, bool& hasHeaders);

// Coded size: H.264 macroblocks are 16x16 and video cards want the same for H.265, so dimensions are padded up to a multiple of 16.
inline int alignCoded(int v) { return (v + 15) & ~15; }

class Encoder {
public:
    Encoder();
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    // Creates the encoder for a width x height source. Must be called on the thread that encodes.
    // allowHardware: use the video card if it passes a short check (correct image, no buffering, fast enough for fps);
    // otherwise, or after a failure, the CPU. HEVC always uses the video card and fails when it does not pass the check.
    bool init(int width, int height, int fps, int bitrateKbps, std::wstring& err, bool allowHardware = false, Codec codec = Codec::H264);
    void shutdown();
    bool ready() const;
    bool hardware() const;
    Codec codec() const;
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
    bool selfTest(std::wstring& err);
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
    // HEVC is decoded by the video card only.
    bool init(int codedW, int codedH, std::wstring& err, Codec codec = Codec::H264);
    void shutdown();
    bool ready() const;
    Codec codec() const;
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
