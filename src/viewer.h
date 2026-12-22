#pragma once
#include "client.h"
#include "events.h"
#include "ui_theme.h"
#include "scaler.h"
#include "videoview.h"
#include <functional>
#include <memory>
#include <set>
#include <map>
#include <string>
#include <vector>
#include <atomic>

class ViewerWindow {
public:
    ViewerWindow(HINSTANCE hInst, HWND owner, std::shared_ptr<ClientSession> session,
                 ClientSessionInfo info, const std::wstring& address,
                 std::function<void(const std::wstring&)> logFn);
    ~ViewerWindow();

    static void registerClass(HINSTANCE hInst);
    bool create();
    HWND hwnd() const { return hwnd_; }
    void setClipboardEnabled(bool v) { clipboardEnabled_ = v; }
    // Before create(). fps 0 keeps the host's own rate; onChange receives what the user picks later.
    void setFps(int fps, std::function<void(int)> onChange) { wantedFps_ = fps; onFpsChange_ = std::move(onChange); }

    // Low-level keyboard hook target (single active viewer).
    static ViewerWindow* g_hookViewer;
    LRESULT onKeyHook(WPARAM wParam, const KBDLLHOOKSTRUCT& k);

private:
    enum ButtonId { BTN_MONITOR = 1, BTN_FIT, BTN_FULL, BTN_FILE, BTN_SAS, BTN_DISC, BTN_FPS, BTN_F11 };
    struct Button {
        RECT r{};
        int id = 0;
        std::wstring label;
        wchar_t glyph = 0;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void computeLayout();
    void layoutButtons();
    void paint(HDC hdc);
    void paintToolbar(Gdiplus::Graphics& g, int W);
    void paintStatus(Gdiplus::Graphics& g, int W, int H);
    void onFrame();
    void onPaint();
    void onMouseMove(int x, int y, WPARAM wParam);
    void onButtonDown(int btn, int x, int y);
    void onButtonUp(int btn, int x, int y);
    void onWheel(int delta, bool horizontal, int sx, int sy);
    void onToolbarClick(int id);
    bool hitButton(int x, int y) const;
    void updateHover(int x, int y);
    void setHoverButton(int id);
    bool mapPoint(int x, int y, bool clampToImage, uint16_t& nx, uint16_t& ny) const;

    bool installHook();
    void uninstallHook();
    void releaseRemoteKeys();
    void suspendHookForMenu();
    void resumeHookAfterMenu();
    void toggleFullscreen();
    void enterFullscreen();
    void exitFullscreen();
    // Full screen has no toolbar: this bar drops down when the pointer rests at the top edge. It is a window of its
    // own because it has to stay above the Direct3D picture; it never takes the focus from the remote session.
    static LRESULT CALLBACK barProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    RECT barRect() const; // screen coordinates
    void trackBar();
    void showBar();
    void hideBar();
    void paintBar(HDC hdc);
    POINT menuPoint(int buttonId) const; // below that button, in screen coordinates
    void chooseMonitor();
    void chooseFps();
    void applyWantedFps();
    void sendFileFlow();
    void disconnectFlow();
    void handleRemoteClosed(const std::wstring& reason);
    void closeSession();
    void startSession();
    struct ReconnectResult;
    void startReconnect();
    void finishReconnect(ReconnectResult& r);
    void showToast(const std::wstring& text, int kind, uint64_t durationMs);
    void setDarkTitleBar();
    void updateScrollbars();
    void applyRemoteClipboard(const std::wstring& text);
    void sendLocalClipboard();
    void applyRemoteCursor(const ClientCursor& c);
    void releaseRemoteCursor();
    bool overRemoteImage(int x, int y) const;
    std::wstring overlayText() const;
    void paintOverlay(HDC hdc, const RECT& r);
    void renderOverlay(int w, int h);
    void invalidateAll();
    void drawVideo();
    void countRendered(uint64_t serial, double paintMs, double scaleMs);
    RECT overlayRect(HDC hdc) const; // empty when there is nothing to show

    HINSTANCE hInst_ = nullptr;
    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    std::shared_ptr<ClientSession> session_;
    ClientSessionInfo info_;
    std::wstring address_;
    int wantedFps_ = 0;
    int hostFps_ = 0; // the rate the host started this session with
    std::function<void(int)> onFpsChange_;
    std::function<void(const std::wstring&)> logFn_;
    float scale_ = 1.0f;
    float S(float v) const { return v * scale_; }

    // Layout
    RECT toolbarRect_{}, statusRect_{}, viewRect_{}, imageRect_{};
    int frameW_ = 0, frameH_ = 0;
    bool fitMode_ = true;
    bool fullscreen_ = false;
    bool wasFitBeforeFullscreen_ = true;
    WINDOWPLACEMENT savedPlacement_{};
    LONG_PTR savedStyle_ = 0, savedExStyle_ = 0;
    int panX_ = 0, panY_ = 0;
    int maxScrollX_ = 0, maxScrollY_ = 0;
    VideoView video_;     // Direct3D; the members below serve the GDI fallback
    int videoRetries_ = 0;
    uint64_t lastSerial_ = 0;
    std::vector<uint8_t> overlayBits_;
    std::wstring overlayKey_;
    FastScaler scaler_;
    std::vector<uint8_t> scaledBuf_;
    // Cached GDI+ chrome (toolbar + status bar) so per-frame paints are pure GDI blits.
    HDC chromeToolbarDC_ = nullptr;
    HDC chromeStatusDC_ = nullptr;
    HBITMAP chromeToolbarBmp_ = nullptr;
    HBITMAP chromeStatusBmp_ = nullptr;
    int chromeW_ = 0, chromeTh_ = 0, chromeSh_ = 0;
    bool toolbarDirty_ = true;
    bool statusDirty_ = true;
    void releaseChrome();
    void ensureChrome(HDC ref, int W, int H);
    std::vector<Button> buttons_;
    int hoverButton_ = 0;

    // Full screen bar
    HWND bar_ = nullptr;
    bool barVisible_ = false;
    uint64_t barSince_ = 0; // since when the pointer rests at the edge (hidden) or is away from the bar (shown)
    uint64_t barPaintedMs_ = 0;

    // Dragging / input
    struct KeyInfo { uint16_t scan = 0; uint32_t flags = 0; };
    uint32_t localDownMask_ = 0;
    bool dragging_ = false;
    bool trackingMouse_ = false;
    bool inViewMouse_ = false;
    uint16_t lastNx_ = 32767, lastNy_ = 32767;
    std::map<uint16_t, KeyInfo> keysDown_;
    std::set<uint16_t> localDownKeys_;

    // Hook
    HHOOK kbHook_ = nullptr;
    bool hookInstalled_ = false;
    bool hookSuspended_ = false;

    // Clipboard
    bool hasIgnoreClipboard_ = false;
    std::wstring ignoreClipboardText_;
    std::wstring lastClipboardText_;
    bool clipboardEnabled_ = true;
    bool clipboardPending_ = false; // copied while another window was active; sent when the user comes back

    // Pointer shape reported by the host (nullptr = arrow)
    HCURSOR remoteCursor_ = nullptr;
    bool remoteCursorOwned_ = false;

    // Status / toasts
    std::wstring transferText_;
    std::wstring toastText_;
    int toastKind_ = 0; // 1 ok, 2 warn, 3 error
    uint64_t toastUntil_ = 0;
    uint64_t hintUntil_ = 0;
    std::atomic<bool> framePosted_{false};
    bool closing_ = false;
    bool reconnecting_ = false;
    std::shared_ptr<std::atomic<bool>> reconnectCancel_;
    // Render statistics (UI thread only)
    bool profile_ = false;
    uint64_t renderedWindowStart_ = 0;
    int renderedFramesWindow_ = 0;
    double renderedFps_ = 0.0;
    uint64_t profileStart_ = 0;
    int profileFrames_ = 0;
    double profilePaintMs_ = 0.0;
    double profileScaleMs_ = 0.0;
};
