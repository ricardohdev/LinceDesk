#include "capture.h"
#include "protocol.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>

// ------------------------------- Monitors -------------------------------

static BOOL CALLBACK enumMonProc(HMONITOR hmon, HDC, LPRECT, LPARAM lp) {
    auto* list = reinterpret_cast<std::vector<MonitorDesc>*>(lp);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi)) {
        MonitorDesc d;
        d.rect = mi.rcMonitor;
        d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        d.device = mi.szDevice;
        list->push_back(d);
    }
    return TRUE;
}

static std::mutex g_testMonitorsMx;
static std::vector<MonitorDesc> g_testMonitors;

void setMonitorsForTest(const std::vector<MonitorDesc>& monitors) {
    std::lock_guard<std::mutex> lk(g_testMonitorsMx);
    g_testMonitors = monitors;
}

bool sameTargets(const std::vector<CaptureTarget>& a, const std::vector<CaptureTarget>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const CaptureTarget& x, const CaptureTarget& y) {
        return x.monitorIndex == y.monitorIndex && x.device == y.device && x.label == y.label && EqualRect(&x.rect, &y.rect);
    });
}

std::vector<MonitorDesc> enumerateMonitors() {
    {
        std::lock_guard<std::mutex> lk(g_testMonitorsMx);
        if (!g_testMonitors.empty()) return g_testMonitors;
    }
    std::vector<MonitorDesc> list;
    EnumDisplayMonitors(nullptr, nullptr, enumMonProc, reinterpret_cast<LPARAM>(&list));
    std::sort(list.begin(), list.end(), [](const MonitorDesc& a, const MonitorDesc& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
        return a.rect.top < b.rect.top;
    });
    for (size_t i = 0; i < list.size(); ++i) {
        wchar_t buf[128];
        int w = list[i].rect.right - list[i].rect.left;
        int h = list[i].rect.bottom - list[i].rect.top;
        swprintf(buf, 128, L"Monitor %zu — %dx%d%s", i + 1, w, h, list[i].primary ? L" (principal)" : L"");
        list[i].label = buf;
    }
    if (list.empty()) {
        MonitorDesc d;
        d.primary = true;
        d.rect = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        d.label = L"Tela principal";
        list.push_back(d);
    }
    return list;
}

std::vector<CaptureTarget> buildCaptureTargets(const std::vector<MonitorDesc>& monitors, int& configMonitor) {
    std::vector<CaptureTarget> targets;
    for (size_t i = 0; i < monitors.size(); ++i) {
        CaptureTarget t;
        t.monitorIndex = int(i);
        t.rect = monitors[i].rect;
        t.label = monitors[i].label;
        t.device = monitors[i].device;
        targets.push_back(t);
    }
    if (monitors.size() > 1) {
        RECT v{ monitors[0].rect };
        for (size_t i = 1; i < monitors.size(); ++i) {
            v.left = std::min(v.left, monitors[i].rect.left);
            v.top = std::min(v.top, monitors[i].rect.top);
            v.right = std::max(v.right, monitors[i].rect.right);
            v.bottom = std::max(v.bottom, monitors[i].rect.bottom);
        }
        CaptureTarget t;
        t.monitorIndex = -1;
        t.rect = v;
        wchar_t buf[128];
        swprintf(buf, 128, L"Todos os monitores — %dx%d", int(v.right - v.left), int(v.bottom - v.top));
        t.label = buf;
        targets.push_back(t);
    }
    if (configMonitor < -1 || configMonitor >= int(targets.size())) configMonitor = 0;
    if (configMonitor == -1) {
        bool found = false;
        for (size_t i = 0; i < targets.size(); ++i) if (targets[i].monitorIndex == -1) { configMonitor = int(i); found = true; break; }
        if (!found) configMonitor = 0;
    }
    return targets;
}

int targetIndexForMonitorConfig(const std::vector<CaptureTarget>& targets, int configMonitor) {
    if (configMonitor < 0) {
        for (size_t i = 0; i < targets.size(); ++i) if (targets[i].monitorIndex == -1) return int(i);
        return 0;
    }
    for (size_t i = 0; i < targets.size(); ++i) if (targets[i].monitorIndex == configMonitor) return int(i);
    return 0;
}

// ------------------------------- Mouse pointer -------------------------------

static bool readCursorBitmap(HCURSOR cur, CursorShape& out) {
    ICONINFO ii{};
    if (!GetIconInfo(cur, &ii)) return false;
    bool ok = false;
    BITMAP bm{};
    HBITMAP src = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    if (src && GetObjectW(src, sizeof(bm), &bm) == sizeof(bm)) {
        const int w = bm.bmWidth, fullH = bm.bmHeight;
        const int h = ii.hbmColor ? fullH : fullH / 2; // monochrome cursors stack the AND and XOR masks
        if (w > 0 && h > 0 && w <= proto::kMaxCursorSize && h <= proto::kMaxCursorSize) {
            HDC dc = GetDC(nullptr);
            auto read = [&](HBITMAP b, int rows, std::vector<uint8_t>& px) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = w;
                bi.bmiHeader.biHeight = -rows;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                px.assign(size_t(w) * rows * 4, 0);
                return GetDIBits(dc, b, 0, UINT(rows), px.data(), &bi, DIB_RGB_COLORS) == rows;
            };
            std::vector<uint8_t> mask;
            const size_t n = size_t(w) * h;
            if (ii.hbmColor) {
                ok = read(ii.hbmColor, h, out.bgra);
                bool hasAlpha = false;
                for (size_t i = 0; ok && i < n && !hasAlpha; ++i) hasAlpha = out.bgra[i * 4 + 3] != 0;
                if (ok && !hasAlpha) {
                    ok = read(ii.hbmMask, h, mask);
                    for (size_t i = 0; ok && i < n; ++i) out.bgra[i * 4 + 3] = mask[i * 4] ? 0 : 255;
                }
            } else if (read(ii.hbmMask, h * 2, mask)) {
                ok = true;
                out.bgra.assign(n * 4, 0);
                for (size_t i = 0; i < n; ++i) {
                    const bool a = mask[i * 4] != 0, x = mask[(n + i) * 4] != 0;
                    uint8_t* p = out.bgra.data() + i * 4;
                    if (a && !x) continue; // transparent
                    p[0] = p[1] = p[2] = (!a && x) ? 255 : 0; // "invert screen" pixels become black
                    p[3] = 255;
                }
            }
            ReleaseDC(nullptr, dc);
            out.w = w; out.h = h;
            out.hotX = std::clamp(int(ii.xHotspot), 0, w - 1);
            out.hotY = std::clamp(int(ii.yHotspot), 0, h - 1);
        }
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return ok;
}

bool pollCursorShape(HCURSOR& lastHandle, bool& haveLast, CursorShape& out) {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) return false; // e.g. secure desktop: keep the current shape
    // A hidden pointer is reported as "default": hosts without a physical mouse hide it all the time.
    HCURSOR cur = (ci.flags & CURSOR_SHOWING) ? ci.hCursor : nullptr;
    if (haveLast && cur == lastHandle) return false;
    haveLast = true;
    lastHandle = cur;
    out = CursorShape{};
    if (!cur) return true;
    static const WORD ids[] = { 32512, 32513, 32514, 32515, 32516, 32642, 32643, 32644, 32645, 32646, 32648, 32649, 32650, 32651 };
    for (WORD id : ids) {
        if (LoadCursorW(nullptr, MAKEINTRESOURCEW(id)) == cur) { // system cursors share one handle across processes
            out.kind = proto::CURSOR_SYSTEM;
            out.systemId = id;
            return true;
        }
    }
    if (readCursorBitmap(cur, out)) out.kind = proto::CURSOR_CUSTOM;
    else out = CursorShape{};
    return true;
}

// ------------------------------- DXGI Desktop Duplication -------------------------------

struct ScreenCapturer::DxgiState {
    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    IDXGIOutput* output = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGIOutputDuplication* duplication = nullptr;
    ID3D11Texture2D* staging = nullptr;
    bool comInit = false;
    int width = 0, height = 0;
    bool haveFrame = false;
};

static bool rectsEqual(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

ScreenCapturer::ScreenCapturer() = default;
ScreenCapturer::~ScreenCapturer() { release(); }

void ScreenCapturer::releaseDxgi() {
    if (!dxgi_) return;
    DxgiState* d = dxgi_;
    dxgi_ = nullptr;
    if (d->duplication) d->duplication->Release();
    if (d->staging) d->staging->Release();
    if (d->context) d->context->Release();
    if (d->device) d->device->Release();
    if (d->output) d->output->Release();
    if (d->adapter) d->adapter->Release();
    if (d->factory) d->factory->Release();
    if (d->comInit) CoUninitialize();
    delete d;
}

void ScreenCapturer::releaseGdi() {
    if (memDC_ && oldBmp_) { SelectObject(memDC_, oldBmp_); oldBmp_ = nullptr; }
    if (bmp_) { DeleteObject(bmp_); bmp_ = nullptr; }
    if (memDC_) { DeleteDC(memDC_); memDC_ = nullptr; }
    if (screenDC_) { ReleaseDC(nullptr, screenDC_); screenDC_ = nullptr; }
    bits_ = nullptr;
}

void ScreenCapturer::release() {
    releaseDxgi();
    releaseGdi();
    buffer_.clear();
    buffer_.shrink_to_fit();
    synthBg_.clear();
    synthBg_.shrink_to_fit();
    synthetic_ = false;
    w_ = h_ = 0;
}

static inline void putPx(uint8_t* p, uint8_t b, uint8_t g, uint8_t r) { p[0] = b; p[1] = g; p[2] = r; p[3] = 255; }

ScreenCapturer::GrabResult ScreenCapturer::grabSynthetic() {
    const int w = w_, h = h_;
    const uint8_t* bg = synthBg_.data();
    // Tests of the exact picture: a CAD-like drawing that is panned, crossed by a moving crosshair, or still.
    wchar_t mode[16] = {};
    if (GetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAD", mode, 16) > 0) {
        const bool pan = wcscmp(mode, L"pan") == 0;
        synthPan_ = pan ? (synthPan_ + 7) % w : 0;
        const bool render = synthCad_.size() != size_t(w) * h * 4;
        if (render) synthCad_.resize(size_t(w) * h * 4);
        for (int sy = 0; render && sy < h; ++sy) {
            for (int sx = 0; sx < w; ++sx) {
                uint8_t* p = synthCad_.data() + (size_t(sy) * w + sx) * 4;
                putPx(p, 48, 40, 33);
                if (sx % 40 == 0 || sy % 40 == 0) putPx(p, 66, 58, 51);
                if ((sx * 3 + sy * 2) % 211 == 0) putPx(p, 0, 0, 255);
                if ((sx + sy * 3) % 173 == 0) putPx(p, 255, 255, 0);
                if (((sx - w / 2) * (sx - w / 2) + (sy - h / 2) * (sy - h / 2)) / 900 % 30 == 7) putPx(p, 0, 255, 255);
                if (sy % 97 < 9 && sx % 300 < 90 && ((sx * 7) ^ (sy * 13)) % 5 < 2) putPx(p, 255, 255, 255); // text-like
            }
        }
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = synthCad_.data() + size_t(pan ? (y + synthPan_ / 2) % h : y) * w * 4;
            uint8_t* o = buffer_.data() + size_t(y) * w * 4;
            memcpy(o, row + size_t(synthPan_) * 4, size_t(w - synthPan_) * 4);
            memcpy(o + size_t(w - synthPan_) * 4, row, size_t(synthPan_) * 4);
        }
        if (wcscmp(mode, L"cross") == 0) {
            const int cx = (synthPhase_ * 11) % w, cy = (synthPhase_ * 7) % h;
            for (int x = 0; x < w; ++x) putPx(buffer_.data() + (size_t(cy) * w + x) * 4, 255, 255, 255);
            for (int y = 0; y < h; ++y) putPx(buffer_.data() + (size_t(y) * w + cx) * 4, 255, 255, 255);
        }
        ++synthPhase_;
        return GrabResult::Updated;
    }
    // Pan benchmark: shift the whole desktop image horizontally a few pixels each frame (~all tiles change).
    if (GetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_PAN", nullptr, 0) > 0) {
        synthPan_ = (synthPan_ + 7) % w;
        const size_t rowBytes = size_t(w) * 4;
        const size_t split = size_t(w - synthPan_) * 4;
        for (int y = 0; y < h; ++y) {
            const uint8_t* s = bg + size_t(y) * rowBytes;
            uint8_t* d = buffer_.data() + size_t(y) * rowBytes;
            memcpy(d, s + size_t(synthPan_) * 4, split);
            memcpy(d + split, s, rowBytes - split);
        }
        ++synthPhase_;
        return GrabResult::Updated;
    }
    memcpy(buffer_.data(), bg, size_t(w) * h * 4);
    ++synthPhase_;
    auto fillRect = [&](int rx, int ry, int rw, int rh, uint8_t b, uint8_t g, uint8_t r) {
        rx = std::max(0, rx); ry = std::max(0, ry);
        int x1 = std::min(w, rx + rw), y1 = std::min(h, ry + rh);
        for (int y = ry; y < y1; ++y) {
            uint8_t* row = buffer_.data() + (size_t(y) * w + rx) * 4;
            for (int x = rx; x < x1; ++x) putPx(row + size_t(x - rx) * 4, b, g, r);
        }
    };
    // Moving "dialog" with a patterned interior.
    int bx = (w / 2) + int(std::cos(synthPhase_ * 0.07) * (w * 0.30));
    int by = (h / 2) + int(std::sin(synthPhase_ * 0.09) * (h * 0.28));
    bx -= 190; by -= 120;
    fillRect(bx - 4, by - 4, 388, 248, 140, 120, 90);
    fillRect(bx, by, 380, 240, 250, 250, 250);
    fillRect(bx, by, 380, 38, 235, 150, 60);
    for (int i = 0; i < 7; ++i) fillRect(bx + 18, by + 58 + i * 24, 120 + ((i * 67 + synthPhase_ * 37) % 230), 9, 205, 130, 60);
    // Moving crosshair lines and a spinner near the top-right corner (partial updates).
    int cx = (w / 3) + ((synthPhase_ * 37) % (w / 2));
    fillRect(cx, 0, 3, h, 60, 60, 60);
    fillRect(0, by + 280, w, 2, 180, 180, 180);
    int sx = w - 160, sy = 110;
    for (int i = 0; i < 8; ++i) {
        double a = synthPhase_ * 0.18 + i * 0.785;
        fillRect(sx + int(std::cos(a) * 26), sy + int(std::sin(a) * 26), 10, 10, 40, 120, 230);
    }
    // Bottom status bar with a moving progress block.
    fillRect(0, h - 70, w, 40, 40, 52, 70);
    fillRect(40 + ((synthPhase_ * 23) % (w - 500)), h - 58, 380, 14, 200, 230, 120);
    return GrabResult::Updated;
}

bool ScreenCapturer::initDxgi(const RECT& rc, std::wstring& err) {
    releaseDxgi();
    auto* d = new DxgiState();
    dxgi_ = d;
    auto fail = [&](const std::wstring& msg) -> bool {
        err = msg;
        releaseDxgi();
        return false;
    };
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) d->comInit = true;
    hr = CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void**>(&d->factory));
    if (FAILED(hr) || !d->factory) return fail(L"DXGI: fábrica indisponível");

    // Try every adapter/output whose desktop rectangle matches the capture target, and keep the first one
    // where Desktop Duplication actually works (hybrid GPU notebooks may expose the same display on several adapters).
    bool anyMatching = false;
    HRESULT lastHr = E_FAIL;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    for (UINT ai = 0; d->adapter == nullptr; ++ai) {
        IDXGIAdapter1* ad = nullptr;
        if (d->factory->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND || !ad) break;
        bool attached = false;
        for (UINT oi = 0; d->adapter == nullptr; ++oi) {
            IDXGIOutput* out = nullptr;
            if (ad->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND || !out) break;
            DXGI_OUTPUT_DESC od{};
            if (!(SUCCEEDED(out->GetDesc(&od)) && od.AttachedToDesktop && rectsEqual(od.DesktopCoordinates, rc))) {
                out->Release();
                continue;
            }
            anyMatching = true;
            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* ctx = nullptr;
            D3D_FEATURE_LEVEL got{};
            HRESULT hDev = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, UINT(std::size(levels)),
                                             D3D11_SDK_VERSION, &dev, &got, &ctx);
            if (FAILED(hDev) || !dev || !ctx) {
                if (ctx) ctx->Release();
                if (dev) dev->Release();
                out->Release();
                lastHr = hDev;
                continue;
            }
            IDXGIOutput1* out1 = nullptr;
            HRESULT hQi = out->QueryInterface(IID_IDXGIOutput1, reinterpret_cast<void**>(&out1));
            IDXGIOutputDuplication* dup = nullptr;
            HRESULT hDup = FAILED(hQi) || !out1 ? hQi : out1->DuplicateOutput(dev, &dup);
            if (out1) out1->Release();
            if (FAILED(hDup) || !dup) {
                lastHr = hDup;
                ctx->Release(); dev->Release(); out->Release();
                continue;
            }
            d->adapter = ad;
            d->output = out;
            d->device = dev;
            d->context = ctx;
            d->duplication = dup;
            attached = true;
        }
        if (!attached) ad->Release();
    }
    if (!d->adapter) {
        if (!anyMatching) return fail(L"DXGI: saída não corresponde à tela (modo virtual)");
        wchar_t code[16];
        swprintf(code, 16, L"%08lX", (unsigned long)lastHr);
        return fail(L"DXGI: duplicação não suportada neste adaptador (0x" + std::wstring(code) + L")");
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w_);
    td.Height = UINT(h_);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = d->device->CreateTexture2D(&td, nullptr, &d->staging);
    if (FAILED(hr) || !d->staging) return fail(L"DXGI: falha ao criar textura de leitura");
    d->width = w_;
    d->height = h_;
    d->haveFrame = false;
    buffer_.assign(size_t(w_) * h_ * 4, 0);
    return true;
}

ScreenCapturer::GrabResult ScreenCapturer::grabDxgiOnce() {
    if (!dxgi_ || !dxgi_->duplication) return GrabResult::Failed;
    DxgiState* d = dxgi_;
    DXGI_OUTDUPL_FRAME_INFO fi{};
    IDXGIResource* res = nullptr;
    HRESULT hr = d->duplication->AcquireNextFrame(d->haveFrame ? 0 : 15, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && !d->haveFrame) {
        // A static desktop may take a moment to deliver the first frame.
        for (int i = 0; i < 4 && hr == DXGI_ERROR_WAIT_TIMEOUT; ++i) {
            hr = d->duplication->AcquireNextFrame(15, &fi, &res);
        }
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return GrabResult::Unchanged;
    if (FAILED(hr) || !res) return GrabResult::Failed;

    ID3D11Texture2D* tex = nullptr;
    hr = res->QueryInterface(IID_ID3D11Texture2D, reinterpret_cast<void**>(&tex));
    res->Release();
    if (FAILED(hr) || !tex) {
        d->duplication->ReleaseFrame();
        return GrabResult::Failed;
    }
    bool newDesktop = !d->haveFrame || fi.LastPresentTime.QuadPart != 0;
    if (newDesktop) d->context->CopyResource(d->staging, tex);
    tex->Release();
    d->duplication->ReleaseFrame();
    if (!newDesktop) return GrabResult::Unchanged;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = d->context->Map(d->staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) return GrabResult::Failed;
    const size_t rowBytes = size_t(w_) * 4;
    const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
    if (mapped.RowPitch == rowBytes) {
        memcpy(buffer_.data(), src, rowBytes * size_t(h_));
    } else {
        for (int y = 0; y < h_; ++y) {
            memcpy(buffer_.data() + size_t(y) * rowBytes, src + size_t(y) * mapped.RowPitch, rowBytes);
        }
    }
    d->context->Unmap(d->staging, 0);
    d->haveFrame = true;
    return GrabResult::Updated;
}

// ------------------------------- GDI fallback -------------------------------

bool ScreenCapturer::initGdi(const RECT&, std::wstring& err) {
    releaseGdi();
    screenDC_ = GetDC(nullptr);
    if (!screenDC_) { err = L"Falha ao acessar a tela."; return false; }
    memDC_ = CreateCompatibleDC(screenDC_);
    if (!memDC_) { err = L"Falha ao criar DC de captura."; releaseGdi(); return false; }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w_;
    bmi.bmiHeader.biHeight = -h_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    bmp_ = CreateDIBSection(memDC_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp_ || !bits) { err = L"Falha ao alocar buffer de captura."; releaseGdi(); return false; }
    bits_ = static_cast<uint8_t*>(bits);
    oldBmp_ = SelectObject(memDC_, bmp_);
    buffer_.clear();
    buffer_.shrink_to_fit();
    return true;
}

ScreenCapturer::GrabResult ScreenCapturer::grabGdi() {
    if (!memDC_ || !bits_) return GrabResult::Failed;
    BOOL ok = BitBlt(memDC_, 0, 0, w_, h_, screenDC_, rc_.left, rc_.top, SRCCOPY);
    if (ok) GdiFlush();
    return ok ? GrabResult::Updated : GrabResult::Failed;
}

// ------------------------------- Public API -------------------------------

bool ScreenCapturer::init(const RECT& rc, std::wstring& err) {
    release();
    rc_ = rc;
    w_ = rc.right - rc.left;
    h_ = rc.bottom - rc.top;
    if (w_ <= 0 || h_ <= 0 || w_ > 16384 || h_ > 16384) { err = L"Região de captura inválida."; return false; }
    if (GetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAPTURE", nullptr, 0) > 0) {
        synthetic_ = true;
        synthPhase_ = 0;
        synthPan_ = 0;
        buffer_.assign(size_t(w_) * h_ * 4, 255);
        synthBg_.assign(size_t(w_) * h_ * 4, 255);
        uint8_t* bg = synthBg_.data();
        for (int y = 0; y < h_; ++y) {
            for (int x = 0; x < w_; ++x) {
                uint8_t* p = bg + (size_t(y) * w_ + x) * 4;
                bool grid = (x % 64 == 0) || (y % 64 == 0);
                bool major = (x % 256 == 0) || (y % 256 == 0);
                if (major) putPx(p, 150, 158, 170);
                else if (grid) putPx(p, 228, 232, 238);
                else putPx(p, 247, 248, 250);
            }
        }
        // Some static "drawing" geometry.
        for (int x = 0; x < w_; ++x) {
            for (int k = 0; k < 3; ++k) {
                int y = int((int64_t(x) * (7 + k * 3) / 13 + 80 + k * 210) % h_);
                for (int t = 0; t < 3 && y + t < h_; ++t) putPx(bg + (size_t(y + t) * w_ + x) * 4, 80, 60, 40);
            }
        }
        for (int y = 60; y < 150; ++y) for (int x = 20; x < 620 && x < w_; ++x) putPx(bg + (size_t(y) * w_ + x) * 4, 110, 80, 45);
        backendInfo_ = L"Sintético (benchmark interno)";
        return true;
    }
    std::wstring dxErr;
    if (initDxgi(rc, dxErr)) {
        backendInfo_ = L"DXGI Desktop Duplication";
        return true;
    }
    // Fall back to GDI BitBlt (virtual desktops spanning multiple outputs, unsupported adapters, RDP sessions...).
    if (initGdi(rc, err)) {
        w_ = rc.right - rc.left;
        h_ = rc.bottom - rc.top;
        backendInfo_ = L"GDI BitBlt (DXGI indisponível: " + dxErr + L")";
        lastDxgiRetryMs_ = GetTickCount64();
        return true;
    }
    return false;
}

ScreenCapturer::GrabResult ScreenCapturer::grab() {
    if (synthetic_) return grabSynthetic();
    if (dxgi_) {
        GrabResult g = grabDxgiOnce();
        if (g != GrabResult::Failed) return g;
        // Access lost (UAC/secure desktop, mode change, lock): recreate duplication once, then fall back to GDI.
        std::wstring err;
        releaseDxgi();
        buffer_.clear();
        buffer_.shrink_to_fit();
        if (initDxgi(rc_, err)) {
            g = grabDxgiOnce();
            if (g != GrabResult::Failed) return g;
            releaseDxgi();
            buffer_.clear();
            buffer_.shrink_to_fit();
        }
        lastDxgiRetryMs_ = GetTickCount64();
        if (initGdi(rc_, err)) {
            backendInfo_ = L"GDI BitBlt (DXGI instável: " + err + L")";
            return grabGdi();
        }
        return GrabResult::Failed;
    }
    // GDI mode: periodically retry DXGI (e.g. after leaving a secure desktop or a display mode change).
    uint64_t now = GetTickCount64();
    if (w_ > 0 && h_ > 0 && now - lastDxgiRetryMs_ >= 2000) {
        lastDxgiRetryMs_ = now;
        std::wstring retryErr;
        if (initDxgi(rc_, retryErr)) {
            releaseGdi();
            backendInfo_ = L"DXGI Desktop Duplication";
            GrabResult g = grabDxgiOnce();
            if (g != GrabResult::Failed) return g;
            releaseDxgi();
            buffer_.clear();
            buffer_.shrink_to_fit();
            if (!initGdi(rc_, retryErr)) return GrabResult::Failed;
            backendInfo_ = L"GDI BitBlt (DXGI instável: " + retryErr + L")";
        }
    }
    return grabGdi();
}
