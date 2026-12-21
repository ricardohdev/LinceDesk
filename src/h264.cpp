#include "h264.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

namespace h264 {
namespace {

const GUID kLowLatency = { STATIC_CODECAPI_AVLowLatencyMode };
const GUID kRateControl = { STATIC_CODECAPI_AVEncCommonRateControlMode };
const GUID kMeanBitRate = { STATIC_CODECAPI_AVEncCommonMeanBitRate };
const GUID kGopSize = { STATIC_CODECAPI_AVEncMPVGOPSize };
const GUID kForceKey = { STATIC_CODECAPI_AVEncVideoForceKeyFrame };
const GUID kQualityVsSpeed = { STATIC_CODECAPI_AVEncCommonQualityVsSpeed };
const GUID kBFrames = { STATIC_CODECAPI_AVEncMPVDefaultBPictureCount };
const GUID kIID_ICodecAPI = { 0x901db4c7, 0x31ce, 0x41a2, { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda } };

template <class T> void safeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

bool mfStartup() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)); });
    return ok;
}

struct ComScope {
    bool owned = false;
    void enter() {
        if (owned) return;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned = SUCCEEDED(hr); // S_OK or S_FALSE must be balanced; RPC_E_CHANGED_MODE still lets us use COM.
    }
    void leave() {
        if (owned) CoUninitialize();
        owned = false;
    }
};

std::wstring hrText(const wchar_t* what, HRESULT hr) {
    wchar_t buf[96];
    swprintf(buf, 96, L"%ls (0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

// Finds a synchronous (software) MFT for the given conversion.
IMFTransform* findMft(const GUID& category, const GUID& inSub, const GUID& outSub, std::wstring& name) {
    MFT_REGISTER_TYPE_INFO in{ MFMediaType_Video, inSub };
    MFT_REGISTER_TYPE_INFO out{ MFMediaType_Video, outSub };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER;
    if (FAILED(MFTEnumEx(category, flags, &in, &out, &acts, &count))) return nullptr;
    IMFTransform* t = nullptr;
    for (UINT32 i = 0; i < count && !t; ++i) {
        if (SUCCEEDED(acts[i]->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(&t)))) {
            WCHAR* fn = nullptr;
            UINT32 len = 0;
            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fn, &len)) && fn) {
                name = fn;
                CoTaskMemFree(fn);
            }
        }
    }
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return t;
}

HRESULT setU32(ICodecAPI* api, const GUID& g, UINT32 v) {
    VARIANT var;
    VariantInit(&var);
    var.vt = VT_UI4;
    var.ulVal = v;
    return api->SetValue(&g, &var);
}

HRESULT setBool(ICodecAPI* api, const GUID& g, bool v) {
    VARIANT var;
    VariantInit(&var);
    var.vt = VT_BOOL;
    var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    return api->SetValue(&g, &var);
}

IMFSample* makeSample(DWORD bytes, IMFMediaBuffer** bufOut) {
    IMFSample* s = nullptr;
    IMFMediaBuffer* b = nullptr;
    if (FAILED(MFCreateSample(&s))) return nullptr;
    if (FAILED(MFCreateMemoryBuffer(bytes, &b))) { s->Release(); return nullptr; }
    s->AddBuffer(b);
    if (bufOut) *bufOut = b;
    else b->Release();
    return s;
}

// Scans an Annex-B stream for NAL unit types.
void nalTypes(const std::vector<uint8_t>& d, bool& hasIdr, bool& hasSps) {
    hasIdr = hasSps = false;
    for (size_t i = 0; i + 3 < d.size(); ++i) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            uint8_t t = d[i + 3] & 0x1F;
            if (t == 5) hasIdr = true;
            if (t == 7) hasSps = true;
            i += 2;
        }
    }
}

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v)); }

} // namespace

// ----------------------------- color conversion -----------------------------

// Splits [0, rows) in chunks (multiples of granule) across up to 8 threads.
template <class F> static void parallelRows(int rows, int granule, F fn) {
    unsigned hw = std::thread::hardware_concurrency();
    int T = std::clamp<int>(hw ? int(hw) : 2, 1, 8);
    if (rows < 256) T = 1;
    int chunk = ((rows + T - 1) / T + granule - 1) / granule * granule;
    std::vector<std::thread> pool;
    for (int t = 1; t < T; ++t) {
        int a = t * chunk, b = std::min(rows, (t + 1) * chunk);
        if (a < b) pool.emplace_back(fn, a, b);
    }
    fn(0, std::min(rows, chunk));
    for (auto& th : pool) th.join();
}

static inline void rgbToY4(const uint8_t* a, const uint8_t* b, const uint8_t* c, const uint8_t* d,
                           uint8_t* y0, uint8_t* y1, uint8_t* uv) {
    y0[0] = uint8_t((77 * a[2] + 150 * a[1] + 29 * a[0] + 128) >> 8);
    y0[1] = uint8_t((77 * b[2] + 150 * b[1] + 29 * b[0] + 128) >> 8);
    y1[0] = uint8_t((77 * c[2] + 150 * c[1] + 29 * c[0] + 128) >> 8);
    y1[1] = uint8_t((77 * d[2] + 150 * d[1] + 29 * d[0] + 128) >> 8);
    int sb = a[0] + b[0] + c[0] + d[0];
    int sg = a[1] + b[1] + c[1] + d[1];
    int sr = a[2] + b[2] + c[2] + d[2];
    // Average of the 4 pixels (sums are x4, hence >> 10); offset keeps the value non-negative and rounds.
    uv[0] = clamp8((-43 * sr - 85 * sg + 128 * sb + 131584) >> 10);
    uv[1] = clamp8((128 * sr - 107 * sg - 21 * sb + 131584) >> 10);
}

void bgraToNv12(const uint8_t* src, int srcStride, int w, int h,
                uint8_t* yPlane, int yPitch, uint8_t* uvPlane, int uvPitch, int codedW, int codedH) {
    // Full-range BT.601. Padding outside w x h replicates the edge pixels.
    parallelRows(codedH, 2, [=](int j0, int j1) {
        const int wEven = std::min(w & ~1, codedW);
        for (int j = j0; j < j1; j += 2) {
            const uint8_t* r0 = src + size_t(std::min(j, h - 1)) * srcStride;
            const uint8_t* r1 = src + size_t(std::min(j + 1, h - 1)) * srcStride;
            uint8_t* y0 = yPlane + size_t(j) * yPitch;
            uint8_t* y1 = y0 + yPitch;
            uint8_t* uv = uvPlane + size_t(j / 2) * uvPitch;
            int i = 0;
            for (; i < wEven; i += 2) {
                const uint8_t* a = r0 + i * 4;
                const uint8_t* c = r1 + i * 4;
                rgbToY4(a, a + 4, c, c + 4, y0 + i, y1 + i, uv + i);
            }
            for (; i < codedW; i += 2) { // right padding / odd width
                int i0 = std::min(i, w - 1), i1 = std::min(i + 1, w - 1);
                rgbToY4(r0 + i0 * 4, r0 + i1 * 4, r1 + i0 * 4, r1 + i1 * 4, y0 + i, y1 + i, uv + i);
            }
        }
    });
}

void nv12ToBgra(const uint8_t* yPlane, int yPitch, const uint8_t* uvPlane, int uvPitch,
                int w, int h, uint8_t* dst, int dstStride) {
    parallelRows(h, 2, [=](int j0, int j1) {
        for (int j = j0; j < j1; ++j) {
            const uint8_t* yr = yPlane + size_t(j) * yPitch;
            const uint8_t* uvr = uvPlane + size_t(j / 2) * uvPitch;
            uint8_t* o = dst + size_t(j) * dstStride;
            for (int i = 0; i < w; i += 2) {
                int u = uvr[i] - 128;
                int v = uvr[i + 1] - 128;
                int db = (454 * u + 128) >> 8;
                int dg = (88 * u + 183 * v + 128) >> 8;
                int dr = (359 * v + 128) >> 8;
                int y = yr[i];
                o[i * 4 + 0] = clamp8(y + db); o[i * 4 + 1] = clamp8(y - dg); o[i * 4 + 2] = clamp8(y + dr); o[i * 4 + 3] = 255;
                if (i + 1 < w) {
                    y = yr[i + 1];
                    o[i * 4 + 4] = clamp8(y + db); o[i * 4 + 5] = clamp8(y - dg); o[i * 4 + 6] = clamp8(y + dr); o[i * 4 + 7] = 255;
                }
            }
        }
    });
}

bool decoderAvailable() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        if (!mfStartup()) return;
        ComScope com;
        com.enter();
        std::wstring name;
        IMFTransform* t = findMft(MFT_CATEGORY_VIDEO_DECODER, MFVideoFormat_H264, MFVideoFormat_NV12, name);
        ok = t != nullptr;
        safeRelease(t);
        com.leave();
    });
    return ok;
}

// ----------------------------------- encoder -----------------------------------

struct Encoder::Impl {
    ComScope com;
    IMFTransform* mft = nullptr;
    ICodecAPI* api = nullptr;
    int w = 0, h = 0, cw = 0, ch = 0, fps = 30;
    LONGLONG frameIndex = 0;
    DWORD outBufSize = 0;
    bool providesSamples = false;
    std::wstring name;
    std::vector<uint8_t> seqHeader;

    void release() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        safeRelease(api);
        safeRelease(mft);
        seqHeader.clear();
        w = h = cw = ch = 0;
        frameIndex = 0;
    }

    bool drain(std::vector<uint8_t>& out) {
        for (;;) {
            MFT_OUTPUT_DATA_BUFFER ob{};
            ob.dwStreamID = 0;
            if (!providesSamples) {
                ob.pSample = makeSample(outBufSize ? outBufSize : DWORD(cw * ch * 2), nullptr);
                if (!ob.pSample) return false;
            }
            DWORD status = 0;
            HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                IMFMediaType* t = nullptr;
                if (FAILED(mft->GetOutputAvailableType(0, 0, &t))) return false;
                hr = mft->SetOutputType(0, t, 0);
                t->Release();
                if (FAILED(hr)) return false;
                continue;
            }
            if (FAILED(hr)) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                return false;
            }
            if (ob.pSample) {
                IMFMediaBuffer* cb = nullptr;
                if (SUCCEEDED(ob.pSample->ConvertToContiguousBuffer(&cb))) {
                    BYTE* data = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(cb->Lock(&data, nullptr, &len))) {
                        out.insert(out.end(), data, data + len);
                        cb->Unlock();
                    }
                    cb->Release();
                }
            }
            safeRelease(ob.pSample);
            safeRelease(ob.pEvents);
        }
    }
};

Encoder::Encoder() : p_(new Impl) {}
Encoder::~Encoder() { shutdown(); delete p_; }
bool Encoder::ready() const { return p_->mft != nullptr; }
int Encoder::width() const { return p_->w; }
int Encoder::height() const { return p_->h; }
int Encoder::codedWidth() const { return p_->cw; }
int Encoder::codedHeight() const { return p_->ch; }
const std::wstring& Encoder::name() const { return p_->name; }

void Encoder::shutdown() {
    p_->release();
    p_->com.leave();
}

bool Encoder::init(int width, int height, int fps, int bitrateKbps, std::wstring& err) {
    shutdown();
    if (width < 16 || height < 16) { err = L"Resolução pequena demais para H.264."; return false; }
    if (!mfStartup()) { err = L"Media Foundation indisponível neste Windows."; return false; }
    Impl& m = *p_;
    m.com.enter();
    m.mft = findMft(MFT_CATEGORY_VIDEO_ENCODER, MFVideoFormat_NV12, MFVideoFormat_H264, m.name);
    if (!m.mft) { err = L"Nenhum codificador H.264 disponível."; shutdown(); return false; }
    m.w = width; m.h = height;
    m.cw = alignCoded(width); m.ch = alignCoded(height);
    m.fps = std::max(1, fps);

    if (SUCCEEDED(m.mft->QueryInterface(kIID_ICodecAPI, reinterpret_cast<void**>(&m.api)))) {
        // Rate control and latency settings must be applied before the media types.
        setBool(m.api, kLowLatency, true);
        setU32(m.api, kRateControl, eAVEncCommonRateControlMode_CBR);
        setU32(m.api, kMeanBitRate, UINT32(bitrateKbps) * 1000u);
        setU32(m.api, kGopSize, UINT32(m.fps) * 60u); // keyframes come on demand; long GOP saves bandwidth
        setU32(m.api, kBFrames, 0);
        setU32(m.api, kQualityVsSpeed, 30);
    }

    IMFMediaType* ot = nullptr;
    IMFMediaType* it = nullptr;
    HRESULT hr = MFCreateMediaType(&ot);
    if (SUCCEEDED(hr)) {
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        ot->SetUINT32(MF_MT_AVG_BITRATE, UINT32(bitrateKbps) * 1000u);
        MFSetAttributeSize(ot, MF_MT_FRAME_SIZE, UINT32(m.cw), UINT32(m.ch));
        MFSetAttributeRatio(ot, MF_MT_FRAME_RATE, UINT32(m.fps), 1);
        MFSetAttributeRatio(ot, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        hr = m.mft->SetOutputType(0, ot, 0);
    }
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&it);
    if (SUCCEEDED(hr)) {
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(it, MF_MT_FRAME_SIZE, UINT32(m.cw), UINT32(m.ch));
        MFSetAttributeRatio(it, MF_MT_FRAME_RATE, UINT32(m.fps), 1);
        MFSetAttributeRatio(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = m.mft->SetInputType(0, it, 0);
    }
    safeRelease(it);
    if (FAILED(hr)) {
        safeRelease(ot);
        err = hrText(L"O codificador H.264 recusou o formato", hr);
        shutdown();
        return false;
    }
    IMFMediaType* cur = nullptr;
    if (SUCCEEDED(m.mft->GetOutputCurrentType(0, &cur))) {
        UINT32 sz = 0;
        if (SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &sz)) && sz > 0) {
            m.seqHeader.resize(sz);
            cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, m.seqHeader.data(), sz, nullptr);
        }
        cur->Release();
    }
    safeRelease(ot);

    MFT_OUTPUT_STREAM_INFO si{};
    if (SUCCEEDED(m.mft->GetOutputStreamInfo(0, &si))) {
        m.outBufSize = si.cbSize;
        m.providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    }
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool Encoder::setBitrate(int kbps) {
    if (!p_->api) return false;
    return SUCCEEDED(setU32(p_->api, kMeanBitRate, UINT32(kbps) * 1000u));
}

bool Encoder::encode(const uint8_t* bgra, int stride, bool forceKey, std::vector<uint8_t>& out, bool& isKey) {
    Impl& m = *p_;
    out.clear();
    isKey = false;
    if (!m.mft) return false;
    if (forceKey && m.api) setU32(m.api, kForceKey, 1);

    const DWORD ySize = DWORD(m.cw) * DWORD(m.ch);
    IMFMediaBuffer* buf = nullptr;
    IMFSample* sample = makeSample(ySize + ySize / 2, &buf);
    if (!sample) return false;
    BYTE* dst = nullptr;
    if (FAILED(buf->Lock(&dst, nullptr, nullptr))) { buf->Release(); sample->Release(); return false; }
    bgraToNv12(bgra, stride, m.w, m.h, dst, m.cw, dst + ySize, m.cw, m.cw, m.ch);
    buf->Unlock();
    buf->SetCurrentLength(ySize + ySize / 2);
    buf->Release();
    const LONGLONG dur = 10000000LL / m.fps;
    sample->SetSampleTime(m.frameIndex * dur);
    sample->SetSampleDuration(dur);
    ++m.frameIndex;

    HRESULT hr = m.mft->ProcessInput(0, sample, 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!m.drain(out)) { sample->Release(); return false; }
        hr = m.mft->ProcessInput(0, sample, 0);
    }
    sample->Release();
    if (FAILED(hr)) return false;
    if (!m.drain(out)) return false;

    bool hasIdr = false, hasSps = false;
    nalTypes(out, hasIdr, hasSps);
    isKey = hasIdr;
    if (hasIdr && !hasSps && !m.seqHeader.empty()) out.insert(out.begin(), m.seqHeader.begin(), m.seqHeader.end());
    return true;
}

// ----------------------------------- decoder -----------------------------------

struct Decoder::Impl {
    ComScope com;
    IMFTransform* mft = nullptr;
    std::wstring name;
    int cw = 0, ch = 0;           // coded size requested by the stream
    UINT32 outW = 0, outH = 0;    // decoder output surface size
    LONG outStride = 0;
    DWORD outBufSize = 0;
    bool providesSamples = false;
    LONGLONG frameIndex = 0;

    bool configureOutput() {
        for (DWORD i = 0;; ++i) {
            IMFMediaType* t = nullptr;
            if (FAILED(mft->GetOutputAvailableType(0, i, &t))) return false;
            GUID sub{};
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFVideoFormat_NV12) {
                HRESULT hr = mft->SetOutputType(0, t, 0);
                if (SUCCEEDED(hr)) {
                    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &outW, &outH);
                    UINT32 s = 0;
                    outStride = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) ? LONG(s) : LONG(outW);
                    if (outStride <= 0) outStride = LONG(outW);
                }
                t->Release();
                if (FAILED(hr)) return false;
                MFT_OUTPUT_STREAM_INFO si{};
                if (SUCCEEDED(mft->GetOutputStreamInfo(0, &si))) {
                    outBufSize = si.cbSize;
                    providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                }
                return true;
            }
            t->Release();
        }
    }

    void release() {
        if (mft) mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        safeRelease(mft);
        cw = ch = 0;
        outW = outH = 0;
        frameIndex = 0;
    }
};

Decoder::Decoder() : p_(new Impl) {}
Decoder::~Decoder() { shutdown(); delete p_; }
bool Decoder::ready() const { return p_->mft != nullptr; }
int Decoder::codedWidth() const { return p_->cw; }
int Decoder::codedHeight() const { return p_->ch; }

void Decoder::shutdown() {
    p_->release();
    p_->com.leave();
}

bool Decoder::init(int codedW, int codedH, std::wstring& err) {
    shutdown();
    if (!mfStartup()) { err = L"Media Foundation indisponível neste Windows."; return false; }
    Impl& m = *p_;
    m.com.enter();
    m.mft = findMft(MFT_CATEGORY_VIDEO_DECODER, MFVideoFormat_H264, MFVideoFormat_NV12, m.name);
    if (!m.mft) { err = L"Nenhum decodificador H.264 disponível."; shutdown(); return false; }
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(m.mft->GetAttributes(&attrs))) {
        attrs->SetUINT32(kLowLatency, TRUE); // one frame in, one frame out
        attrs->Release();
    }
    m.cw = codedW; m.ch = codedH;
    IMFMediaType* it = nullptr;
    HRESULT hr = MFCreateMediaType(&it);
    if (SUCCEEDED(hr)) {
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(it, MF_MT_FRAME_SIZE, UINT32(codedW), UINT32(codedH));
        MFSetAttributeRatio(it, MF_MT_FRAME_RATE, 30, 1);
        MFSetAttributeRatio(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = m.mft->SetInputType(0, it, 0);
        it->Release();
    }
    if (FAILED(hr)) { err = hrText(L"O decodificador H.264 recusou o formato", hr); shutdown(); return false; }
    if (!m.configureOutput()) { err = L"O decodificador H.264 não oferece saída NV12."; shutdown(); return false; }
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool Decoder::decode(const uint8_t* data, size_t len, int outW, int outH, uint8_t* bgra, bool& got) {
    Impl& m = *p_;
    got = false;
    if (!m.mft || len == 0) return false;
    IMFMediaBuffer* buf = nullptr;
    IMFSample* sample = makeSample(DWORD(len), &buf);
    if (!sample) return false;
    BYTE* dst = nullptr;
    if (FAILED(buf->Lock(&dst, nullptr, nullptr))) { buf->Release(); sample->Release(); return false; }
    memcpy(dst, data, len);
    buf->Unlock();
    buf->SetCurrentLength(DWORD(len));
    buf->Release();
    sample->SetSampleTime(m.frameIndex * 333333);
    sample->SetSampleDuration(333333);
    ++m.frameIndex;

    auto drain = [&]() -> bool {
        for (;;) {
            MFT_OUTPUT_DATA_BUFFER ob{};
            ob.dwStreamID = 0;
            if (!m.providesSamples) {
                DWORD need = m.outBufSize ? m.outBufSize : DWORD(m.outStride) * m.outH * 3 / 2;
                ob.pSample = makeSample(need, nullptr);
                if (!ob.pSample) return false;
            }
            DWORD status = 0;
            HRESULT hr = m.mft->ProcessOutput(0, 1, &ob, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                if (!m.configureOutput()) return false;
                continue;
            }
            if (FAILED(hr)) {
                safeRelease(ob.pSample);
                safeRelease(ob.pEvents);
                return false;
            }
            if (ob.pSample) {
                IMFMediaBuffer* ob1 = nullptr;
                if (SUCCEEDED(ob.pSample->GetBufferByIndex(0, &ob1))) {
                    IMF2DBuffer* b2 = nullptr;
                    BYTE* base = nullptr;
                    LONG pitch = 0;
                    bool locked2d = false;
                    DWORD curLen = 0;
                    if (SUCCEEDED(ob1->QueryInterface(__uuidof(IMF2DBuffer), reinterpret_cast<void**>(&b2))) &&
                        SUCCEEDED(b2->Lock2D(&base, &pitch))) {
                        locked2d = true;
                    } else if (SUCCEEDED(ob1->Lock(&base, nullptr, &curLen))) {
                        pitch = m.outStride;
                    } else {
                        base = nullptr;
                    }
                    if (base && pitch > 0) {
                        int w = std::min<int>(outW, int(m.outW));
                        int h = std::min<int>(outH, int(m.outH));
                        const uint8_t* yp = base;
                        const uint8_t* uvp = base + size_t(pitch) * m.outH;
                        nv12ToBgra(yp, pitch, uvp, pitch, w, h, bgra, outW * 4);
                        got = true;
                    }
                    if (locked2d) b2->Unlock2D();
                    else if (base) ob1->Unlock();
                    safeRelease(b2);
                    ob1->Release();
                }
            }
            safeRelease(ob.pSample);
            safeRelease(ob.pEvents);
        }
    };

    HRESULT hr = m.mft->ProcessInput(0, sample, 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!drain()) { sample->Release(); return false; }
        hr = m.mft->ProcessInput(0, sample, 0);
    }
    sample->Release();
    if (FAILED(hr)) return false;
    return drain();
}

} // namespace h264
