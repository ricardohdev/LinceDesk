#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

struct MonitorDesc {
    RECT rect{};
    bool primary = false;
    std::wstring label;
    std::wstring device;
};

std::vector<MonitorDesc> enumerateMonitors();
// Tests only: replaces the real monitor list (an empty list restores it).
void setMonitorsForTest(const std::vector<MonitorDesc>& monitors);

struct CaptureTarget {
    int monitorIndex = -1; // -1 = all monitors (virtual desktop)
    RECT rect{};
    std::wstring label;
    std::wstring device; // display device name; empty for the virtual desktop
};
bool sameTargets(const std::vector<CaptureTarget>& a, const std::vector<CaptureTarget>& b);

// Shape of the host mouse pointer (the pointer itself is never part of the captured image).
struct CursorShape {
    uint8_t kind = 0;      // proto::CursorKind
    uint16_t systemId = 0; // IDC_* ordinal when kind == CURSOR_SYSTEM
    int w = 0, h = 0, hotX = 0, hotY = 0;
    std::vector<uint8_t> bgra;
};
// Returns true and fills out when the pointer shape differs from the one behind lastHandle.
bool pollCursorShape(HCURSOR& lastHandle, bool& haveLast, CursorShape& out);

std::vector<CaptureTarget> buildCaptureTargets(const std::vector<MonitorDesc>& monitors, int& configMonitor);
// Maps a host config value (-1 = all monitors, >=0 physical monitor index) to a capture target index.
int targetIndexForMonitorConfig(const std::vector<CaptureTarget>& targets, int configMonitor);

// Captures the physical desktop region into a top-down 32bpp BGRA buffer.
// Prefers DXGI Desktop Duplication (GPU, sub-5 ms on 1080p) and falls back to GDI BitBlt
// (e.g. for virtual "all monitors" targets or when duplication is unavailable).
// No cursor is included and no display topology / virtual driver is touched.
class ScreenCapturer {
public:
    enum class GrabResult { Updated, Unchanged, Failed };

    ScreenCapturer();
    ~ScreenCapturer();
    ScreenCapturer(const ScreenCapturer&) = delete;
    ScreenCapturer& operator=(const ScreenCapturer&) = delete;

    bool init(const RECT& rc, std::wstring& err);
    void release();
    GrabResult grab();
    int width() const { return w_; }
    int height() const { return h_; }
    uint8_t* data() { return (dxgi_ || synthetic_) ? buffer_.data() : bits_; }
    const uint8_t* data() const { return (dxgi_ || synthetic_) ? buffer_.data() : bits_; }
    RECT rect() const { return rc_; }
    bool usingDxgi() const { return dxgi_ != nullptr; }
    const std::wstring& backendInfo() const { return backendInfo_; }

private:
    struct DxgiState;

    bool initGdi(const RECT& rc, std::wstring& err);
    bool initDxgi(const RECT& rc, std::wstring& err);
    void releaseGdi();
    void releaseDxgi();
    GrabResult grabGdi();
    GrabResult grabDxgiOnce();

    RECT rc_{};
    int w_ = 0, h_ = 0;
    // GDI fallback
    HDC screenDC_ = nullptr;
    HDC memDC_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    uint8_t* bits_ = nullptr;
    // DXGI path
    DxgiState* dxgi_ = nullptr;
    std::vector<uint8_t> buffer_;
    std::wstring backendInfo_;
    uint64_t lastDxgiRetryMs_ = 0;
    // Internal benchmark mode (env LINCEDESK_SYNTHETIC_CAPTURE=1): no screen readback, synthetic animated frames.
    bool synthetic_ = false;
    int synthPhase_ = 0;
    int synthPan_ = 0;
    std::vector<uint8_t> synthBg_;
    std::vector<uint8_t> synthCad_; // still CAD drawing, rendered once so that tests do not measure its cost
    GrabResult grabSynthetic();
};
