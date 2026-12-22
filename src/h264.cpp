#include "h264.h"
#include "workpool.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <immintrin.h>

namespace h264 {
namespace {

const GUID kLowLatency = { STATIC_CODECAPI_AVLowLatencyMode };
const GUID kRateControl = { STATIC_CODECAPI_AVEncCommonRateControlMode };
const GUID kMeanBitRate = { STATIC_CODECAPI_AVEncCommonMeanBitRate };
const GUID kMaxBitRate = { STATIC_CODECAPI_AVEncCommonMaxBitRate };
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

const GUID& subtype(Codec c) { return c == Codec::HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264; }
const wchar_t* codecName(Codec c) { return c == Codec::HEVC ? L"H.265" : L"H.264"; }

std::vector<IMFActivate*> hardwareEncoders(Codec codec) {
    MFT_REGISTER_TYPE_INFO in{ MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO out{ MFMediaType_Video, subtype(codec) };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    std::vector<IMFActivate*> r;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out, &acts, &count))) return r;
    r.assign(acts, acts + count);
    CoTaskMemFree(acts);
    return r;
}

// Hardware MFTs are asynchronous: they announce through events when they want input or have output.
class MftEvents final : public IMFAsyncCallback {
public:
    explicit MftEvents(IMFMediaEventGenerator* g) : gen_(g) { gen_->AddRef(); }

    bool start() { return SUCCEEDED(gen_->BeginGetEvent(this, nullptr)); }
    bool waitInput(int ms) { return wait(needInput_, ms); }
    bool waitOutput(int ms) { return wait(haveOutput_, ms); }
    void close() {
        std::lock_guard<std::mutex> lk(mx_);
        failed_ = true;
        cv_.notify_all();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** v) override {
        if (!v) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) { *v = this; AddRef(); return S_OK; }
        *v = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&refs_)); }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return ULONG(n);
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* res) override {
        IMFMediaEvent* ev = nullptr;
        MediaEventType type = MEUnknown;
        HRESULT status = S_OK;
        bool ok = SUCCEEDED(gen_->EndGetEvent(res, &ev)) && ev;
        if (ok) {
            ev->GetType(&type);
            ev->GetStatus(&status);
            ev->Release();
        }
        std::lock_guard<std::mutex> lk(mx_);
        if (!ok || FAILED(status) || type == MEError) failed_ = true;
        else if (type == METransformNeedInput) ++needInput_;
        else if (type == METransformHaveOutput) ++haveOutput_;
        if (!failed_ && FAILED(gen_->BeginGetEvent(this, nullptr))) failed_ = true;
        cv_.notify_all();
        return S_OK;
    }

private:
    ~MftEvents() { gen_->Release(); }
    bool wait(int& counter, int ms) {
        std::unique_lock<std::mutex> lk(mx_);
        cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return failed_ || counter > 0; });
        if (failed_ || counter <= 0) return false;
        --counter;
        return true;
    }

    LONG refs_ = 1;
    IMFMediaEventGenerator* gen_;
    std::mutex mx_;
    std::condition_variable cv_;
    int needInput_ = 0, haveOutput_ = 0;
    bool failed_ = false;
};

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

// Direct3D 11 device on the first video card that decodes H.265 (8-bit, 4:2:0). Null when there is none.
ID3D11Device* createHevcDevice() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
    ID3D11Device* found = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; !found && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, nullptr, nullptr))) {
            ID3D11VideoDevice* video = nullptr;
            BOOL ok = FALSE;
            if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&video)))) {
                if (FAILED(video->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, DXGI_FORMAT_NV12, &ok))) ok = FALSE;
                video->Release();
            }
            ID3D10Multithread* mt = nullptr;
            if (ok && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) {
                mt->SetMultithreadProtected(TRUE); // the decoder uses the device from its own threads
                mt->Release();
                found = dev;
            } else {
                dev->Release();
            }
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}

std::atomic<int> gHevcForTest{ -1 };

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v)); }

} // namespace

void inspectAccessUnit(Codec codec, const std::vector<uint8_t>& d, bool& hasKey, bool& hasHeaders) {
    hasKey = hasHeaders = false;
    for (size_t i = 0; i + 3 < d.size(); ++i) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (codec == Codec::HEVC) {
                const uint8_t t = (d[i + 3] >> 1) & 0x3F;
                if (t == 19 || t == 20) hasKey = true; // IDR_W_RADL, IDR_N_LP
                if (t == 33) hasHeaders = true;
            } else {
                const uint8_t t = d[i + 3] & 0x1F;
                if (t == 5) hasKey = true;
                if (t == 7) hasHeaders = true;
            }
            i += 2;
        }
    }
}

// ----------------------------- color conversion -----------------------------

// Splits [0, rows) in chunks (multiples of granule) across up to 4 threads.
template <class F> static void parallelRows(int rows, int granule, F fn) {
    unsigned hw = std::thread::hardware_concurrency();
    int T = std::clamp<int>(hw ? int(hw) : 2, 1, 4);
    if (rows < 256) T = 1;
    int chunk = ((rows + T - 1) / T + granule - 1) / granule * granule;
    WorkPool::instance().run(T, [&](int t) {
        const int a = t * chunk, b = std::min(rows, (t + 1) * chunk);
        if (a < b) fn(a, b);
    });
}

static bool haveAvx2() {
    static const bool ok = __builtin_cpu_supports("avx2");
    return ok;
}

// The AVX2 kernels give exactly the same bytes as the scalar code; both return how many pixels they converted.
__attribute__((target("avx2")))
static int bgraToNv12RowsAvx2(const uint8_t* r0, const uint8_t* r1, uint8_t* y0, uint8_t* y1, uint8_t* uv, int w) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i cy = _mm256_set1_epi64x(0x0000004D0096001DLL);  // b 29, g 150, r 77
    const __m256i cu = _mm256_set1_epi64x(int64_t(0x0000FFD5FFAB0080ULL)); // b 128, g -85, r -43
    const __m256i cv = _mm256_set1_epi64x(int64_t(0x00000080FF95FFEBULL)); // b -21, g -107, r 128
    const __m256i ry = _mm256_set1_epi32(128), ruv = _mm256_set1_epi32(131584);
    const __m256i order = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
    int i = 0;
    for (; i + 8 <= w; i += 8) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r0 + i * 4));
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r1 + i * 4));
        const __m256i al = _mm256_unpacklo_epi8(a, zero), ah = _mm256_unpackhi_epi8(a, zero);
        const __m256i cl = _mm256_unpacklo_epi8(c, zero), ch = _mm256_unpackhi_epi8(c, zero);
        const __m256i ya = _mm256_srli_epi32(_mm256_add_epi32(_mm256_hadd_epi32(_mm256_madd_epi16(al, cy), _mm256_madd_epi16(ah, cy)), ry), 8);
        const __m256i yc = _mm256_srli_epi32(_mm256_add_epi32(_mm256_hadd_epi32(_mm256_madd_epi16(cl, cy), _mm256_madd_epi16(ch, cy)), ry), 8);
        __m256i p = _mm256_packs_epi32(ya, yc);
        p = _mm256_permutevar8x32_epi32(_mm256_packus_epi16(p, p), order);
        const __m128i yy = _mm256_castsi256_si128(p);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(y0 + i), yy);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(y1 + i), _mm_srli_si128(yy, 8));
        const __m256i sl = _mm256_add_epi16(al, cl), sh = _mm256_add_epi16(ah, ch);
        const __m256i s = _mm256_add_epi16(_mm256_unpacklo_epi64(sl, sh), _mm256_unpackhi_epi64(sl, sh)); // 2x2 sums
        __m256i q = _mm256_hadd_epi32(_mm256_madd_epi16(s, cu), _mm256_madd_epi16(s, cv)); // u u v v per lane
        q = _mm256_shuffle_epi32(_mm256_srai_epi32(_mm256_add_epi32(q, ruv), 10), _MM_SHUFFLE(3, 1, 2, 0));
        q = _mm256_packs_epi32(q, q);
        q = _mm256_permutevar8x32_epi32(_mm256_packus_epi16(q, q), order);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(uv + i), _mm256_castsi256_si128(q));
    }
    return i;
}

__attribute__((target("avx2")))
static int nv12ToBgraRowAvx2(const uint8_t* yr, const uint8_t* uvr, uint8_t* o, int w) {
    const __m256i k128 = _mm256_set1_epi16(128), ff = _mm256_set1_epi8(-1);
    const __m256i c198 = _mm256_set1_epi16(198), c88 = _mm256_set1_epi16(88), c73 = _mm256_set1_epi16(73), c103 = _mm256_set1_epi16(103);
    int i = 0;
    for (; i + 16 <= w; i += 16) {
        const __m256i y = _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(yr + i)));
        const __m256i t = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(uvr + i))), k128);
        const __m256i u = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(t, 0xA0), 0xA0);
        const __m256i v = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(t, 0xF5), 0xF5);
        // 454 = 256 + 198, 183 = 256 - 73, 359 = 256 + 103: the split keeps every product inside 16 bits.
        const __m256i db = _mm256_add_epi16(u, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(u, c198), k128), 8));
        const __m256i dg = _mm256_add_epi16(v, _mm256_srai_epi16(_mm256_add_epi16(_mm256_sub_epi16(_mm256_mullo_epi16(u, c88), _mm256_mullo_epi16(v, c73)), k128), 8));
        const __m256i dr = _mm256_add_epi16(v, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(v, c103), k128), 8));
        const __m256i b = _mm256_add_epi16(y, db), g = _mm256_sub_epi16(y, dg), r = _mm256_add_epi16(y, dr);
        const __m256i bg = _mm256_unpacklo_epi8(_mm256_packus_epi16(b, b), _mm256_packus_epi16(g, g));
        const __m256i ra = _mm256_unpacklo_epi8(_mm256_packus_epi16(r, r), ff);
        const __m256i lo = _mm256_unpacklo_epi16(bg, ra), hi = _mm256_unpackhi_epi16(bg, ra);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + i * 4), _mm256_permute2x128_si256(lo, hi, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + i * 4 + 32), _mm256_permute2x128_si256(lo, hi, 0x31));
    }
    return i;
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
            int i = haveAvx2() ? bgraToNv12RowsAvx2(r0, r1, y0, y1, uv, wEven) : 0;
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
            for (int i = haveAvx2() ? nv12ToBgraRowAvx2(yr, uvr, o, w) : 0; i < w; i += 2) {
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

void setHevcSupportForTest(HevcSupport v) { gHevcForTest = int(v); }

HevcSupport hevcDecodeSupport() {
    if (const int t = gHevcForTest; t >= 0) return HevcSupport(t);
    static std::once_flag once;
    static HevcSupport result = HevcSupport::NoExtension;
    std::call_once(once, [] {
        if (!mfStartup()) return;
        ComScope com;
        com.enter();
        std::wstring name;
        IMFTransform* t = findMft(MFT_CATEGORY_VIDEO_DECODER, MFVideoFormat_HEVC, MFVideoFormat_NV12, name);
        if (t) {
            ID3D11Device* dev = createHevcDevice();
            result = dev ? HevcSupport::Ok : HevcSupport::NoHardware;
            safeRelease(dev);
        }
        safeRelease(t);
        com.leave();
    });
    return result;
}

// ----------------------------------- encoder -----------------------------------

struct Encoder::Impl {
    static constexpr int kHwTimeoutMs = 500;
    ComScope com;
    IMFTransform* mft = nullptr;
    MftEvents* events = nullptr;    // set only for hardware encoders
    bool hardwareBroken = false;    // H.264 failed once: stay on the CPU for the rest of the session
    Codec codec = Codec::H264;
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
        if (events) {
            events->close();
            IMFShutdown* sd = nullptr;
            if (SUCCEEDED(mft->QueryInterface(__uuidof(IMFShutdown), reinterpret_cast<void**>(&sd)))) {
                sd->Shutdown();
                sd->Release();
            }
        }
        safeRelease(events);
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
                if (events && !events->waitOutput(kHwTimeoutMs)) return false; // announced again after the change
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
            if (events) return true; // one output per event
        }
    }
};

Encoder::Encoder() : p_(new Impl) {}
Encoder::~Encoder() { shutdown(); delete p_; }
bool Encoder::ready() const { return p_->mft != nullptr; }
bool Encoder::hardware() const { return p_->events != nullptr; }
Codec Encoder::codec() const { return p_->codec; }
int Encoder::width() const { return p_->w; }
int Encoder::height() const { return p_->h; }
int Encoder::codedWidth() const { return p_->cw; }
int Encoder::codedHeight() const { return p_->ch; }
const std::wstring& Encoder::name() const { return p_->name; }

void Encoder::shutdown() {
    p_->release();
    p_->com.leave();
}

bool Encoder::init(int width, int height, int fps, int bitrateKbps, std::wstring& err, bool allowHardware, Codec codec) {
    shutdown();
    const int least = codec == Codec::HEVC ? 48 : 16;
    if (width < least || height < least) { err = std::wstring(L"Resolução pequena demais para ") + codecName(codec) + L"."; return false; }
    if (!mfStartup()) { err = L"Media Foundation indisponível neste Windows."; return false; }
    Impl& m = *p_;
    m.com.enter();
    m.codec = codec;
    const bool hevc = codec == Codec::HEVC;
    if (hevc || (allowHardware && !m.hardwareBroken)) {
        bool ok = false;
        err = L"nenhuma placa de vídeo com codificador compatível";
        for (IMFActivate* act : hardwareEncoders(codec)) {
            if (!ok && SUCCEEDED(act->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(&m.mft)))) {
                WCHAR* fn = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fn, &len)) && fn) {
                    m.name = fn;
                    CoTaskMemFree(fn);
                }
                IMFAttributes* attrs = nullptr;
                IMFMediaEventGenerator* gen = nullptr;
                if (SUCCEEDED(m.mft->GetAttributes(&attrs))) {
                    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    attrs->Release();
                }
                if (SUCCEEDED(m.mft->QueryInterface(__uuidof(IMFMediaEventGenerator), reinterpret_cast<void**>(&gen)))) {
                    m.events = new MftEvents(gen);
                    gen->Release();
                    ok = m.events->start() && configure(width, height, fps, bitrateKbps, err) && selfTest(err);
                }
                if (!ok) m.release();
            }
            act->Release();
        }
        if (ok) return true;
        if (hevc) { shutdown(); return false; }
        m.hardwareBroken = true;
        err.clear();
    }
    m.mft = findMft(MFT_CATEGORY_VIDEO_ENCODER, MFVideoFormat_NV12, MFVideoFormat_H264, m.name);
    if (!m.mft) { err = L"Nenhum codificador H.264 disponível."; shutdown(); return false; }
    if (configure(width, height, fps, bitrateKbps, err)) return true;
    shutdown();
    return false;
}

// Drivers can accept the format and still buffer frames, ignore keyframe requests or output garbage.
bool Encoder::selfTest(std::wstring& err) {
    Impl& m = *p_;
    const int w = m.w, h = m.h;
    std::vector<uint8_t> src(size_t(w) * h * 4), back(src.size()), au;
    Decoder dec;
    std::wstring decErr;
    // The host may lack the HEVC extension, which only decoding needs. The client then reports a picture it cannot use.
    const bool canDecode = dec.init(m.cw, m.ch, decErr, m.codec);
    if (!canDecode && m.codec == Codec::H264) { err = decErr; return false; }
    double lastMs = 0;
    for (int i = 0; i < 4; ++i) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint8_t* p = &src[(size_t(y) * w + x) * 4];
                p[0] = x < w / 2 ? 40 : 210;
                p[1] = y < h / 2 ? 60 : 190;
                p[2] = uint8_t(80 + i * 30);
                p[3] = 255;
            }
        const bool wantKey = i == 0 || i == 2;
        bool key = false, got = false;
        const auto t0 = std::chrono::steady_clock::now();
        if (!encode(src.data(), w * 4, wantKey, au, key)) { err = L"a placa de vídeo falhou ao codificar"; return false; }
        if (au.empty()) { err = L"a placa de vídeo retém quadros"; return false; }
        if (wantKey && !key) { err = L"a placa de vídeo ignora pedidos de quadro-chave"; return false; }
        lastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!canDecode) continue;
        if (!dec.decode(au.data(), au.size(), w, h, back.data(), got) || !got) { err = L"o vídeo da placa não pôde ser decodificado"; return false; }
        uint64_t diff = 0, n = 0;
        for (size_t k = 0; k + 2 < src.size(); k += 4 * 37, ++n)
            for (int c = 0; c < 3; ++c) diff += uint64_t(std::abs(int(src[k + c]) - int(back[k + c])));
        if (diff > n * 3 * 10) { err = L"a placa de vídeo gerou uma imagem errada"; return false; }
    }
    if (lastMs < 800.0 / m.fps) return true; // leaves time for capture and sending
    err = L"placa de vídeo lenta demais: " + std::to_wstring(int(lastMs + 0.5)) + L" ms por quadro para " + std::to_wstring(m.fps) + L" fps";
    return false;
}

bool Encoder::configure(int width, int height, int fps, int bitrateKbps, std::wstring& err) {
    Impl& m = *p_;
    m.w = width; m.h = height;
    m.cw = alignCoded(width); m.ch = alignCoded(height);
    m.fps = std::max(1, fps);

    if (SUCCEEDED(m.mft->QueryInterface(kIID_ICodecAPI, reinterpret_cast<void**>(&m.api)))) {
        // Rate control and latency settings must be applied before the media types.
        setBool(m.api, kLowLatency, true);
        // Video cards pad CBR up to the full bitrate and ignore later changes to it; capped VBR does neither.
        setU32(m.api, kRateControl, m.events ? eAVEncCommonRateControlMode_PeakConstrainedVBR : eAVEncCommonRateControlMode_CBR);
        if (m.events) setU32(m.api, kMaxBitRate, UINT32(bitrateKbps) * 1000u);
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
        ot->SetGUID(MF_MT_SUBTYPE, subtype(m.codec));
        ot->SetUINT32(MF_MT_AVG_BITRATE, UINT32(bitrateKbps) * 1000u);
        MFSetAttributeSize(ot, MF_MT_FRAME_SIZE, UINT32(m.cw), UINT32(m.ch));
        MFSetAttributeRatio(ot, MF_MT_FRAME_RATE, UINT32(m.fps), 1);
        MFSetAttributeRatio(ot, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, m.codec == Codec::HEVC ? UINT32(eAVEncH265VProfile_Main_420_8) : UINT32(eAVEncH264VProfile_Main));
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
        err = hrText((std::wstring(L"O codificador ") + codecName(m.codec) + L" recusou o formato").c_str(), hr);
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
    if (p_->events) setU32(p_->api, kMaxBitRate, UINT32(kbps) * 1000u);
    return SUCCEEDED(setU32(p_->api, kMeanBitRate, UINT32(kbps) * 1000u));
}

void Encoder::convert(const uint8_t* bgra, int stride, std::vector<uint8_t>& nv12) const {
    const Impl& m = *p_;
    const size_t ySize = size_t(m.cw) * m.ch;
    nv12.resize(ySize + ySize / 2);
    bgraToNv12(bgra, stride, m.w, m.h, nv12.data(), m.cw, nv12.data() + ySize, m.cw, m.cw, m.ch);
}

bool Encoder::encode(const uint8_t* bgra, int stride, bool forceKey, std::vector<uint8_t>& out, bool& isKey) {
    std::vector<uint8_t> nv12;
    if (p_->mft) convert(bgra, stride, nv12);
    return encodeNv12(nv12, forceKey, out, isKey);
}

bool Encoder::encodeNv12(const std::vector<uint8_t>& nv12, bool forceKey, std::vector<uint8_t>& out, bool& isKey) {
    Impl& m = *p_;
    out.clear();
    isKey = false;
    if (!m.mft || nv12.size() != size_t(m.cw) * m.ch * 3 / 2) return false;
    if (forceKey && m.api) setU32(m.api, kForceKey, 1);

    const DWORD ySize = DWORD(m.cw) * DWORD(m.ch);
    IMFMediaBuffer* buf = nullptr;
    IMFSample* sample = makeSample(ySize + ySize / 2, &buf);
    if (!sample) return false;
    BYTE* dst = nullptr;
    if (FAILED(buf->Lock(&dst, nullptr, nullptr))) { buf->Release(); sample->Release(); return false; }
    memcpy(dst, nv12.data(), nv12.size());
    buf->Unlock();
    buf->SetCurrentLength(ySize + ySize / 2);
    buf->Release();
    const LONGLONG dur = 10000000LL / m.fps;
    sample->SetSampleTime(m.frameIndex * dur);
    sample->SetSampleDuration(dur);
    ++m.frameIndex;

    // On a hardware failure the caller restarts the encoder, which then comes back on the CPU.
    if (m.events && !m.events->waitInput(Impl::kHwTimeoutMs)) {
        m.hardwareBroken = true;
        sample->Release();
        return false;
    }
    HRESULT hr = m.mft->ProcessInput(0, sample, 0);
    if (!m.events && hr == MF_E_NOTACCEPTING) {
        if (!m.drain(out)) { sample->Release(); return false; }
        hr = m.mft->ProcessInput(0, sample, 0);
    }
    sample->Release();
    if (FAILED(hr) || (m.events && !m.events->waitOutput(Impl::kHwTimeoutMs)) || !m.drain(out)) {
        if (m.events) m.hardwareBroken = true;
        return false;
    }

    bool hasIdr = false, hasSps = false;
    inspectAccessUnit(m.codec, out, hasIdr, hasSps);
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
    Codec codec = Codec::H264;
    // HEVC only: the video card decodes into textures, copied to staging to be read.
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IMFDXGIDeviceManager* manager = nullptr;
    ID3D11Texture2D* staging = nullptr;
    UINT stagingW = 0, stagingH = 0;

    bool attachVideoCard() {
        device = createHevcDevice();
        if (!device) return false;
        device->GetImmediateContext(&context);
        UINT token = 0;
        return SUCCEEDED(MFCreateDXGIDeviceManager(&token, &manager)) && SUCCEEDED(manager->ResetDevice(device, token)) &&
               SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager)));
    }

    // Writes a decoded picture in the format decode() promises. yp and uvp are the planes, availW x availH pixels.
    static void writePicture(const uint8_t* yp, const uint8_t* uvp, LONG pitch, int availW, int availH, int outW, int outH, uint8_t* out, bool nv12) {
        const int w = std::min(outW, availW), h = std::min(outH, availH);
        if (!nv12) {
            nv12ToBgra(yp, pitch, uvp, pitch, w, h, out, outW * 4);
            return;
        }
        const int uvRow = (outW + 1) / 2 * 2;
        uint8_t* uv = out + size_t(outW) * outH;
        for (int y = 0; y < h; ++y) memcpy(out + size_t(y) * outW, yp + size_t(y) * pitch, size_t(w));
        for (int y = 0; y < (h + 1) / 2; ++y) memcpy(uv + size_t(y) * uvRow, uvp + size_t(y) * pitch, size_t((w + 1) / 2) * 2);
    }

    // False when the buffer is not a texture of the video card, or could not be read.
    bool readTexture(IMFMediaBuffer* buffer, int outW, int outH, uint8_t* out, bool nv12) {
        IMFDXGIBuffer* dx = nullptr;
        if (!device || FAILED(buffer->QueryInterface(__uuidof(IMFDXGIBuffer), reinterpret_cast<void**>(&dx)))) return false;
        ID3D11Texture2D* tex = nullptr;
        UINT slice = 0;
        bool ok = SUCCEEDED(dx->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && SUCCEEDED(dx->GetSubresourceIndex(&slice));
        dx->Release();
        if (ok) {
            // The texture is taller than the picture (the hardware aligns it), so its own size says where the UV plane starts.
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (!staging || stagingW != d.Width || stagingH != d.Height) {
                safeRelease(staging);
                stagingW = d.Width; stagingH = d.Height;
                d.MipLevels = d.ArraySize = 1;
                d.Usage = D3D11_USAGE_STAGING;
                d.BindFlags = d.MiscFlags = 0;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (d.Format != DXGI_FORMAT_NV12 || FAILED(device->CreateTexture2D(&d, nullptr, &staging))) staging = nullptr;
            }
            D3D11_MAPPED_SUBRESOURCE map{};
            if (staging) context->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, slice, nullptr);
            ok = staging && SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &map));
            if (ok) {
                const uint8_t* yp = static_cast<const uint8_t*>(map.pData);
                writePicture(yp, yp + size_t(map.RowPitch) * stagingH, LONG(map.RowPitch), int(stagingW), int(stagingH), outW, outH, out, nv12);
                context->Unmap(staging, 0);
            }
        }
        safeRelease(tex);
        return ok;
    }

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
        safeRelease(staging);
        safeRelease(manager);
        safeRelease(context);
        safeRelease(device);
        cw = ch = 0;
        outW = outH = 0;
        frameIndex = 0;
    }
};

Decoder::Decoder() : p_(new Impl) {}
Decoder::~Decoder() { shutdown(); delete p_; }
bool Decoder::ready() const { return p_->mft != nullptr; }
Codec Decoder::codec() const { return p_->codec; }
int Decoder::codedWidth() const { return p_->cw; }
int Decoder::codedHeight() const { return p_->ch; }

void Decoder::shutdown() {
    p_->release();
    p_->com.leave();
}

bool Decoder::init(int codedW, int codedH, std::wstring& err, Codec codec) {
    shutdown();
    if (!mfStartup()) { err = L"Media Foundation indisponível neste Windows."; return false; }
    Impl& m = *p_;
    m.com.enter();
    m.codec = codec;
    m.mft = findMft(MFT_CATEGORY_VIDEO_DECODER, subtype(codec), MFVideoFormat_NV12, m.name);
    if (!m.mft) { err = std::wstring(L"Nenhum decodificador ") + codecName(codec) + L" disponível."; shutdown(); return false; }
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(m.mft->GetAttributes(&attrs))) {
        attrs->SetUINT32(kLowLatency, TRUE); // one frame in, one frame out
        attrs->Release();
    }
    if (codec == Codec::HEVC && !m.attachVideoCard()) { err = L"A placa de vídeo não decodifica H.265."; shutdown(); return false; }
    m.cw = codedW; m.ch = codedH;
    IMFMediaType* it = nullptr;
    HRESULT hr = MFCreateMediaType(&it);
    if (SUCCEEDED(hr)) {
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, subtype(codec));
        if (codec == Codec::HEVC) it->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
        MFSetAttributeSize(it, MF_MT_FRAME_SIZE, UINT32(codedW), UINT32(codedH));
        MFSetAttributeRatio(it, MF_MT_FRAME_RATE, 30, 1);
        MFSetAttributeRatio(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = m.mft->SetInputType(0, it, 0);
        it->Release();
    }
    if (FAILED(hr)) { err = hrText((std::wstring(L"O decodificador ") + codecName(codec) + L" recusou o formato").c_str(), hr); shutdown(); return false; }
    if (!m.configureOutput()) { err = std::wstring(L"O decodificador ") + codecName(codec) + L" não oferece saída NV12."; shutdown(); return false; }
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool Decoder::decode(const uint8_t* data, size_t len, int outW, int outH, uint8_t* out, bool& got, bool nv12) {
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
                const bool haveBuffer = SUCCEEDED(ob.pSample->GetBufferByIndex(0, &ob1));
                if (haveBuffer && m.readTexture(ob1, outW, outH, out, nv12)) {
                    got = true;
                    ob1->Release();
                } else if (haveBuffer) {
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
                        Impl::writePicture(base, base + size_t(pitch) * m.outH, pitch, int(m.outW), int(m.outH), outW, outH, out, nv12);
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
