#include "viewer.h"
#include "common.h"
#include "protocol.h"
#include "input.h"
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cwchar>
#include <thread>

using namespace Gdiplus;

ViewerWindow* ViewerWindow::g_hookViewer = nullptr;

static LRESULT CALLBACK viewerKbHookProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && ViewerWindow::g_hookViewer) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (!(k->flags & LLKHF_INJECTED)) {
            if (ViewerWindow::g_hookViewer->onKeyHook(wParam, *k)) return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

namespace {
constexpr UINT kBarTimer = 3;
constexpr uint64_t kBarShowMs = 300; // passing by the edge, or clicking a menu of the remote program there, is not enough
constexpr uint64_t kBarHideMs = 600;
constexpr float kBarW = 1040.0f, kBarH = 49.0f;
}

static inline int sxFromLParam(LPARAM lp) { return int(short(LOWORD(lp))); }
static inline int syFromLParam(LPARAM lp) { return int(short(HIWORD(lp))); }

static std::wstring shortTargetLabel(const std::wstring& label) {
    size_t p = label.find(L" —");
    std::wstring s = (p == std::wstring::npos) ? label : label.substr(0, p);
    return s;
}

static void blitDib1to1(HDC hdc, int dx, int dy, int dw, int dh, const uint8_t* bits, int bw, int bh) {
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bw;
    bmi.bmiHeader.biHeight = -bh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(hdc, COLORONCOLOR);
    StretchDIBits(hdc, dx, dy, dw, dh, 0, 0, bw, bh, bits, &bmi, DIB_RGB_COLORS, SRCCOPY);
}

static std::wstring fmt(const wchar_t* f, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, f);
    _vsnwprintf(buf, 511, f, ap);
    va_end(ap);
    buf[511] = 0;
    return buf;
}

struct ViewerWindow::ReconnectResult {
    std::shared_ptr<ClientSession> session; // null: gave up
    ClientSessionInfo info;
    std::wstring error;
};

ViewerWindow::ViewerWindow(HINSTANCE hInst, HWND owner, std::shared_ptr<ClientSession> session,
                           ClientSessionInfo info, const std::wstring& address,
                           std::function<void(const std::wstring&)> logFn)
    : hInst_(hInst), owner_(owner), session_(std::move(session)), info_(std::move(info)),
      address_(address), logFn_(std::move(logFn)) {}

ViewerWindow::~ViewerWindow() {
    if (g_hookViewer == this) g_hookViewer = nullptr;
    if (hookInstalled_) {
        UnhookWindowsHookEx(kbHook_);
        kbHook_ = nullptr;
        hookInstalled_ = false;
    }
    if (session_) session_->close();
    releaseRemoteCursor();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void ViewerWindow::registerClass(HINSTANCE hInst) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    // Redraw everything on resize instead of letting Windows move the old pixels around.
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &ViewerWindow::wndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(101));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"LinceDeskViewer";
    RegisterClassExW(&wc);
    registered = true;
}

bool ViewerWindow::create() {
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int workW = work.right - work.left, workH = work.bottom - work.top;
    int rw = 1536, rh = 864;
    if (!info_.targets.empty()) {
        int idx = std::clamp(info_.currentTarget, 0, int(info_.targets.size()) - 1);
        rw = std::max(1, int(info_.targets[idx].rect.right - info_.targets[idx].rect.left));
        rh = std::max(1, int(info_.targets[idx].rect.bottom - info_.targets[idx].rect.top));
    }
    int W = std::clamp(int(rw * 0.72), 1040, std::max(1040, workW - 60));
    int H = std::clamp(int(rh * 0.72) + 120, 680, std::max(680, workH - 60));
    W = std::min(W, workW - 20);
    H = std::min(H, workH - 20);
    int X = work.left + (workW - W) / 2;
    int Y = work.top + (workH - H) / 2;
    std::wstring title = L"LinceDesk — " + (info_.hostName.empty() ? address_ : info_.hostName) + L" (" + address_ + L")";
    hwnd_ = CreateWindowExW(0, L"LinceDeskViewer", title.c_str(),
                            WS_OVERLAPPEDWINDOW | WS_HSCROLL | WS_VSCROLL | WS_CLIPCHILDREN,
                            X, Y, W, H, owner_, nullptr, hInst_, this);
    if (!hwnd_) return false;

    video_.create(hwnd_, hInst_);
    startSession();
    applyWantedFps();
    showToast(L"Conectado. Clique na imagem para controlar o computador remoto.", 1, 5000);
    hintUntil_ = net::nowMs() + 12000;
    ShowWindow(hwnd_, SW_SHOW);
    setDarkTitleBar();
    UpdateWindow(hwnd_);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    installHook();
    return true;
}

void ViewerWindow::startSession() {
    ClientCallbacks cbs;
    cbs.onFrame = [this] {
        if (!framePosted_.exchange(true)) {
            if (hwnd_) PostMessageW(hwnd_, kMsgClientFrame, 0, 0);
        }
    };
    cbs.onClipboard = [this](const std::wstring& t) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientClipboard, 0, reinterpret_cast<LPARAM>(new std::wstring(t)));
    };
    cbs.onClosed = [this](const std::wstring& r) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientClosed, 0, reinterpret_cast<LPARAM>(new std::wstring(r)));
    };
    cbs.onTransfer = [this](const ClientTransferEvent& ev) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientTransfer, 0, reinterpret_cast<LPARAM>(new ClientTransferEvent(ev)));
    };
    cbs.onNotice = [this](const std::wstring& t) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientNotice, 0, reinterpret_cast<LPARAM>(new std::wstring(t)));
    };
    cbs.onSessionInfo = [this](const ClientSessionInfo& i) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientSessionInfo, 0, reinterpret_cast<LPARAM>(new ClientSessionInfo(i)));
    };
    cbs.onCursor = [this](const ClientCursor& c) {
        if (hwnd_) PostMessageW(hwnd_, kMsgClientCursor, 0, reinterpret_cast<LPARAM>(new ClientCursor(c)));
    };
    session_->setNv12Output(video_.active());
    session_->start(std::move(cbs));
}

LRESULT CALLBACK ViewerWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* self = static_cast<ViewerWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    auto* self = reinterpret_cast<ViewerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->proc(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ViewerWindow::setDarkTitleBar() { theme::applyTitleBar(hwnd_); }

void ViewerWindow::showToast(const std::wstring& text, int kind, uint64_t durationMs) {
    toastText_ = text;
    toastKind_ = kind;
    toastUntil_ = net::nowMs() + durationMs;
    statusDirty_ = true;
    if (!hwnd_) return;
    if (fullscreen_) invalidateAll();
    else if (statusRect_.right > statusRect_.left) InvalidateRect(hwnd_, &statusRect_, FALSE);
}

std::wstring ViewerWindow::overlayText() const {
    if (reconnecting_) return L"Conexão perdida — reconectando…";
    return fullscreen_ && net::nowMs() < toastUntil_ ? toastText_ : L"";
}

RECT ViewerWindow::overlayRect(HDC hdc) const {
    RECT r{};
    const std::wstring text = overlayText();
    if (text.empty()) return r;
    Graphics g(hdc);
    const int W = int(viewRect_.right - viewRect_.left);
    const int w = std::min(W, int(theme::measureTextWidth(g, text, S(14), theme::F_REG)) + int(S(40)));
    r.left = (W - w) / 2;
    r.right = r.left + w;
    r.top = viewRect_.top + int(S(16)) + (barVisible_ ? int(S(kBarH)) : 0);
    r.bottom = r.top + int(S(36));
    return r;
}

// Draws the overlay text to overlayBits_ (BGRA), only when something changed.
void ViewerWindow::renderOverlay(int w, int h) {
    const std::wstring text = overlayText();
    const uint32_t color = !reconnecting_ && toastKind_ == 1 ? 0xD7E2F2 : (reconnecting_ || toastKind_ == 2 ? 0xFDE68A : 0xFCA5A5);
    const std::wstring key = text + L'|' + std::to_wstring(color) + L'|' + std::to_wstring(w) + L'x' + std::to_wstring(h);
    if (key == overlayKey_) return;
    overlayKey_ = key;
    overlayBits_.assign(size_t(w) * h * 4, 255);
    Bitmap bmp(w, h, w * 4, PixelFormat32bppRGB, overlayBits_.data());
    Graphics g(&bmp);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    SolidBrush bg(theme::col(theme::kPanel));
    g.FillRectangle(&bg, 0, 0, w, h);
    theme::drawText(g, text, RectF(S(8), 0, float(w) - S(16), float(h)), S(14), theme::col(color), theme::F_REG, 1, 1, true);
    g.Flush(FlushIntentionSync);
}

void ViewerWindow::paintOverlay(HDC hdc, const RECT& r) {
    const int w = int(r.right - r.left), h = int(r.bottom - r.top);
    if (w <= 0 || h <= 0) return;
    renderOverlay(w, h);
    blitDib1to1(hdc, r.left, r.top, w, h, overlayBits_.data(), w, h);
}

void ViewerWindow::invalidateAll() {
    if (!hwnd_) return;
    InvalidateRect(hwnd_, nullptr, FALSE);
    drawVideo();
}

// Direct3D path: shows the newest picture right away, without waiting for WM_PAINT.
void ViewerWindow::drawVideo() {
    if (!hwnd_ || !video_.active()) return;
    const uint64_t t0 = net::nowUs();
    VideoFrame f;
    if (session_) session_->snapshotVideo(f); // keeps the last picture while reconnecting
    if (f.data && (f.w != frameW_ || f.h != frameH_)) f.data.reset(); // onFrame updates the layout first
    VideoView::Overlay ov;
    if (!overlayText().empty()) {
        HDC dc = GetDC(hwnd_);
        const RECT r = overlayRect(dc);
        ReleaseDC(hwnd_, dc);
        ov = { &overlayBits_, int(r.left - viewRect_.left), int(r.top - viewRect_.top), int(r.right - r.left), int(r.bottom - r.top) };
        if (ov.w > 0 && ov.h > 0) renderOverlay(ov.w, ov.h);
    }
    if (video_.draw(f, viewRect_, imageRect_, ov)) {
        if (f.data) countRendered(f.serial, double(net::nowUs() - t0) / 1000.0, 0.0);
        return;
    }
    // Driver reset or removed: try once more, then keep drawing with GDI.
    video_.destroy();
    if (videoRetries_++ < 3 && video_.create(hwnd_, hInst_)) {
        if (logFn_) logFn_(L"Direct3D reiniciado.");
    } else if (logFn_) {
        logFn_(L"Direct3D indisponível; usando o desenho compatível.");
    }
    if (session_) session_->setNv12Output(video_.active());
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ViewerWindow::releaseChrome() {
    if (chromeToolbarDC_) { DeleteDC(chromeToolbarDC_); chromeToolbarDC_ = nullptr; }
    if (chromeStatusDC_) { DeleteDC(chromeStatusDC_); chromeStatusDC_ = nullptr; }
    if (chromeToolbarBmp_) { DeleteObject(chromeToolbarBmp_); chromeToolbarBmp_ = nullptr; }
    if (chromeStatusBmp_) { DeleteObject(chromeStatusBmp_); chromeStatusBmp_ = nullptr; }
    chromeW_ = chromeTh_ = chromeSh_ = 0;
    toolbarDirty_ = statusDirty_ = true;
}

void ViewerWindow::ensureChrome(HDC ref, int W, int H) {
    if (fullscreen_ || !hwnd_ || W <= 0 || H <= 0) return;
    int th = int(toolbarRect_.bottom - toolbarRect_.top);
    int sh = int(statusRect_.bottom - statusRect_.top);
    if (th <= 0 || sh <= 0) return;
    if (!chromeToolbarDC_ || !chromeStatusDC_ || chromeW_ != W || chromeTh_ != th || chromeSh_ != sh) {
        releaseChrome();
        chromeToolbarDC_ = CreateCompatibleDC(ref);
        chromeStatusDC_ = CreateCompatibleDC(ref);
        chromeToolbarBmp_ = CreateCompatibleBitmap(ref, W, th);
        chromeStatusBmp_ = CreateCompatibleBitmap(ref, W, sh);
        if (!chromeToolbarDC_ || !chromeStatusDC_ || !chromeToolbarBmp_ || !chromeStatusBmp_) {
            releaseChrome();
            return;
        }
        SelectObject(chromeToolbarDC_, chromeToolbarBmp_);
        SelectObject(chromeStatusDC_, chromeStatusBmp_);
        chromeW_ = W; chromeTh_ = th; chromeSh_ = sh;
        toolbarDirty_ = statusDirty_ = true;
    }
    if (toolbarDirty_) {
        Graphics g(chromeToolbarDC_);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        paintToolbar(g, W);
        g.Flush();
        toolbarDirty_ = false;
    }
    if (statusDirty_) {
        Graphics g(chromeStatusDC_);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        paintStatus(g, W, H);
        g.Flush();
        statusDirty_ = false;
    }
}

void ViewerWindow::layoutButtons() {
    buttons_.clear();
    RECT rc{};
    if (fullscreen_) {
        const RECT bar = barRect();
        rc.right = bar.right - bar.left;
    } else {
        GetClientRect(hwnd_, &rc);
    }
    int W = rc.right;
    const bool iconsOnly = fullscreen_ && W < int(S(850)); // small screen with large scaling
    int x = W - int(S(14));
    int top = int(S(8)), h = int(S(32));
    auto add = [&](int id, const std::wstring& label, wchar_t glyph, int logicalW) {
        Button b;
        int bw = int(S(float(logicalW)));
        x -= bw;
        b.r = { x, top, x + bw, top + h };
        b.id = id;
        b.label = label;
        b.glyph = glyph;
        buttons_.insert(buttons_.begin(), b);
        x -= int(S(6));
    };
    std::wstring monLabel = L"Tela";
    if (!info_.targets.empty()) {
        int idx = std::clamp(info_.currentTarget, 0, int(info_.targets.size()) - 1);
        monLabel = shortTargetLabel(info_.targets[idx].label);
    }
    add(BTN_DISC, L"Desconectar", 0, 106);
    add(BTN_SAS, iconsOnly ? L"" : L"Ctrl+Alt+Del", 0xE72E, iconsOnly ? 34 : 116);
    add(BTN_FILE, iconsOnly ? L"" : L"Enviar", 0xE8B7, iconsOnly ? 34 : 92);
    if (fullscreen_) {
        add(BTN_F11, L"F11", 0xE765, 70); // the key itself is taken by this window
        add(BTN_FULL, iconsOnly ? L"Sair" : L"Sair da tela cheia", 0xE73F, iconsOnly ? 70 : 158);
    } else {
        add(BTN_FULL, L"Tela cheia", 0xE740, 106);
        add(BTN_FIT, fitMode_ ? L"Ajustar" : L"100%", 0, 86);
    }
    add(BTN_FPS, std::to_wstring(info_.fps) + L" fps", 0xE9D9, 90);
    add(BTN_MONITOR, monLabel, 0xE7F4, 152);
}

void ViewerWindow::updateScrollbars() {
    if (!hwnd_ || fullscreen_) return;
    int viewW = std::max(1, int(viewRect_.right - viewRect_.left));
    int viewH = std::max(1, int(viewRect_.bottom - viewRect_.top));
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    if (maxScrollX_ > 0) {
        si.nMin = 0; si.nMax = maxScrollX_ + viewW - 1; si.nPage = UINT(viewW); si.nPos = panX_;
    } else {
        si.nMin = 0; si.nMax = viewW - 1; si.nPage = UINT(viewW); si.nPos = 0;
    }
    SetScrollInfo(hwnd_, SB_HORZ, &si, TRUE);
    if (maxScrollY_ > 0) {
        si.nMin = 0; si.nMax = maxScrollY_ + viewH - 1; si.nPage = UINT(viewH); si.nPos = panY_;
    } else {
        si.nMin = 0; si.nMax = viewH - 1; si.nPage = UINT(viewH); si.nPos = 0;
    }
    SetScrollInfo(hwnd_, SB_VERT, &si, TRUE);
}

void ViewerWindow::computeLayout() {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int W = rc.right, H = rc.bottom;
    int th = fullscreen_ ? 0 : int(S(49));
    int sh = fullscreen_ ? 0 : int(S(28));
    toolbarRect_ = { 0, 0, W, th };
    statusRect_ = { 0, H - sh, W, H };
    viewRect_ = { 0, th, W, std::max(th, H - sh) };
    layoutButtons();
    if (frameW_ <= 0 || frameH_ <= 0 || W <= 0 || H <= 0 || viewRect_.bottom <= viewRect_.top) {
        imageRect_ = { 0, 0, 0, 0 };
        maxScrollX_ = maxScrollY_ = 0;
        if (!fullscreen_) updateScrollbars();
        return;
    }
    int vw = int(viewRect_.right - viewRect_.left);
    int vh = int(viewRect_.bottom - viewRect_.top);
    int vx = int(viewRect_.left), vy = int(viewRect_.top);
    if (fitMode_) {
        double sc = std::min(double(vw) / double(frameW_), double(vh) / double(frameH_));
        if (sc <= 0) sc = 1.0;
        int iw = std::max(1, int(llround(frameW_ * sc)));
        int ih = std::max(1, int(llround(frameH_ * sc)));
        if (iw > vw) iw = vw;
        if (ih > vh) ih = vh;
        const int x = vx + (vw - iw) / 2, y = vy + (vh - ih) / 2;
        imageRect_ = { x, y, x + iw, y + ih };
        panX_ = panY_ = 0;
        maxScrollX_ = maxScrollY_ = 0;
    } else {
        int iw = frameW_, ih = frameH_;
        maxScrollX_ = std::max(0, iw - vw);
        maxScrollY_ = std::max(0, ih - vh);
        panX_ = std::clamp(panX_, 0, maxScrollX_);
        panY_ = std::clamp(panY_, 0, maxScrollY_);
        int x = vx + (iw < vw ? (vw - iw) / 2 : 0) - panX_;
        int y = vy + (ih < vh ? (vh - ih) / 2 : 0) - panY_;
        imageRect_ = { x, y, x + iw, y + ih };
    }
    if (!fullscreen_) updateScrollbars();
}

bool ViewerWindow::mapPoint(int x, int y, bool clampToImage, uint16_t& nx, uint16_t& ny) const {
    int iw = int(imageRect_.right - imageRect_.left);
    int ih = int(imageRect_.bottom - imageRect_.top);
    if (frameW_ <= 0 || frameH_ <= 0 || iw <= 1 || ih <= 1) return false;
    int rx = x - int(imageRect_.left);
    int ry = y - int(imageRect_.top);
    if (!clampToImage && (rx < 0 || ry < 0 || rx >= iw || ry >= ih)) return false;
    rx = std::clamp(rx, 0, iw - 1);
    ry = std::clamp(ry, 0, ih - 1);
    int64_t vx = (int64_t(rx) * 65535 + (iw - 1) / 2) / (iw - 1);
    int64_t vy = (int64_t(ry) * 65535 + (ih - 1) / 2) / (ih - 1);
    nx = uint16_t(std::clamp<int64_t>(vx, 0, 65535));
    ny = uint16_t(std::clamp<int64_t>(vy, 0, 65535));
    return true;
}

void ViewerWindow::paintToolbar(Graphics& g, int W) {
    int th = fullscreen_ ? int(S(kBarH)) : int(toolbarRect_.bottom - toolbarRect_.top);
    SolidBrush bg(theme::col(theme::kPanel));
    g.FillRectangle(&bg, 0, 0, W, th);
    Pen line(theme::col(theme::kBorder), 1.0f);
    g.DrawLine(&line, 0.0f, float(th) - 0.5f, float(W), float(th) - 0.5f);

    float pad = S(18);
    // Connection dot
    theme::fillCircle(g, pad + S(4), S(20), S(4.5f), theme::col(theme::kSuccess));
    float textX = pad + S(18);
    float rightLimit = W - S(14);
    int leftMostBtn = W;
    for (auto& b : buttons_) leftMostBtn = std::min(leftMostBtn, int(b.r.left));
    float avail = float(leftMostBtn) - textX - S(12);
    std::wstring host = info_.hostName.empty() ? address_ : info_.hostName;
    std::wstring sub = address_;
    int rtt = session_ ? session_->latencyMs() : -1;
    if (rtt >= 0) sub += L"  •  " + std::to_wstring(rtt) + L" ms";
    else sub += L"  •  conectando…";
    if (fullscreen_ && !transferText_.empty()) sub = transferText_; // there is no status bar to show it
    theme::drawText(g, host, RectF(textX, S(5), avail, S(22)), S(15), theme::col(theme::kText), theme::F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    theme::drawText(g, sub, RectF(textX, S(25), avail, S(18)), S(11.5f), theme::col(theme::kTextDim), theme::F_REG, 0, 0, true, theme::monoFont());
    (void)rightLimit;

    for (auto& b : buttons_) {
        RectF r(float(b.r.left), float(b.r.top), float(b.r.right - b.r.left), float(b.r.bottom - b.r.top));
        bool hover = (b.id == hoverButton_);
        bool active = (b.id == BTN_FIT && fitMode_);
        Color fill, border, text;
        if (b.id == BTN_DISC) {
            fill = theme::col(hover ? 0x4A1D25 : 0x2C151B);
            border = theme::col(hover ? 0xB33A4A : 0x5A2A34);
            text = theme::col(0xFECACA);
        } else if (active) {
            fill = theme::col(hover ? 0x1E4272 : theme::kPrimaryBg);
            border = theme::col(theme::kPrimary, 190);
            text = theme::col(0xCFE6FF);
        } else {
            fill = theme::col(hover ? 0x1D2D49 : 0x15223A);
            border = theme::col(hover ? 0x35507A : 0x243755);
            text = theme::col(hover ? 0xFFFFFF : 0xD7E2F2);
        }
        theme::fillRound(g, r, S(8), fill);
        theme::drawRound(g, r, S(8), border, 1.0f);
        float px = S(12.5f);
        if (b.glyph != 0) {
            theme::drawGlyph(g, b.glyph, RectF(r.X + S(8), r.Y, S(18), r.Height), S(13), text, 1, 1);
            theme::drawText(g, b.label, RectF(r.X + S(28), r.Y, r.Width - S(33), r.Height), px, text, theme::F_BOLD, 0, 1, true, L"Segoe UI Semibold");
        } else {
            theme::drawText(g, b.label, RectF(r.X + S(4), r.Y, r.Width - S(8), r.Height), px, text, theme::F_BOLD, 1, 1, true, L"Segoe UI Semibold");
        }
    }
}

void ViewerWindow::paintStatus(Graphics& g, int W, int H) {
    int sh = int(statusRect_.bottom - statusRect_.top);
    if (sh <= 0) return;
    int top = 0; // drawn into a cached bitmap of height sh (blitted at the bottom of the window)
    SolidBrush bg(theme::col(theme::kBgDeep));
    g.FillRectangle(&bg, 0, top, W, sh);
    Pen line(theme::col(theme::kBorderSoft), 1.0f);
    g.DrawLine(&line, 0.0f, float(top) + 0.5f, float(W), float(top) + 0.5f);
    float fh = S(11.5f);
    float cy = float(top) + float(sh) / 2.0f;
    float textTop = cy - S(9);
    float x = S(16);
    const wchar_t* state = reconnecting_ ? L"Reconectando" : L"Conectado";
    const uint32_t stateCol = reconnecting_ ? 0xFDE68A : theme::kAccentText;
    theme::fillCircle(g, x + S(4), cy, S(3.2f), theme::col(reconnecting_ ? stateCol : theme::kSuccess));
    x += S(14);
    theme::drawText(g, state, RectF(x, textTop, S(100), S(18)), fh, theme::col(stateCol), theme::F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    x += theme::measureTextWidth(g, state, fh, theme::F_BOLD, L"Segoe UI Semibold") + S(10);
    std::wstring stats = fmt(L"%.0f fps  •  %.2f MB/s  •  %d×%d", renderedFps_, session_ ? session_->mbps() : 0.0, frameW_, frameH_);
    theme::drawText(g, stats, RectF(x, textTop, S(260), S(18)), fh, theme::col(theme::kTextDim), theme::F_REG, 0, 0, false);
    float statsW = theme::measureTextWidth(g, stats, fh, theme::F_REG) + S(28);

    uint64_t now = net::nowMs();
    std::wstring right;
    Color rightCol = theme::col(theme::kTextMute);
    if (!toastText_.empty() && now < toastUntil_) {
        right = toastText_;
        rightCol = theme::col(toastKind_ == 1 ? theme::kAccentText : (toastKind_ == 2 ? 0xFDE68A : 0xFCA5A5));
    } else if (!transferText_.empty()) {
        right = transferText_;
        rightCol = theme::col(theme::kPrimaryText);
    } else if (now < hintUntil_) {
        right = L"F11: tela cheia  •  Ctrl+Alt+End: Ctrl+Alt+Del  •  arraste arquivos para enviar";
    } else {
        right = L"F11: tela cheia  •  Ctrl+Alt+End: Ctrl+Alt+Del";
    }
    float rx = x + statsW;
    float rw = float(W) - S(14) - rx;
    if (rw > S(60)) {
        theme::drawText(g, right, RectF(rx, textTop, rw, S(18)), fh, rightCol, theme::F_REG, 2, 0, true);
    }
}

void ViewerWindow::paint(HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int W = rc.right, H = rc.bottom;
    if (W <= 0 || H <= 0) return;
    const uint64_t paintT0 = net::nowUs();

    double scaleMs = 0.0;
    bool hasFrame = false;
    uint64_t serial = 0;
    // The Direct3D child covers the view; status bar updates alone must not redraw the picture either.
    if (!video_.hasPicture() && RectVisible(hdc, &viewRect_)) {
        const RECT toast = overlayRect(hdc);
        const int clipState = SaveDC(hdc);
        if (toast.right > toast.left) ExcludeClipRect(hdc, toast.left, toast.top, toast.right, toast.bottom);

        // Viewport background (repainted without flicker; chrome is blitted from cached bitmaps).
        RECT vr = viewRect_;
        {
            // Fill only the letterbox area: painting under the image first caused a dark flash (flicker) on every frame.
            int saved = SaveDC(hdc);
            if (frameW_ > 0 && frameH_ > 0 && imageRect_.right > imageRect_.left && imageRect_.bottom > imageRect_.top && session_) {
                ExcludeClipRect(hdc, imageRect_.left, imageRect_.top, imageRect_.right, imageRect_.bottom);
            }
            HBRUSH vb = CreateSolidBrush(RGB(4, 7, 13));
            FillRect(hdc, &vr, vb);
            DeleteObject(vb);
            RestoreDC(hdc, saved);
        }

        if (frameW_ > 0 && frameH_ > 0 && imageRect_.right > imageRect_.left && imageRect_.bottom > imageRect_.top && session_) {
            std::shared_ptr<const std::vector<uint8_t>> snap;
            int sw = 0, sh = 0, st = 0;
            VideoFrame vf;
            if (session_->snapshotVideo(vf)) serial = vf.serial;
            vf.data.reset();
            if (session_->snapshotFrame(snap, sw, sh, st) && snap) {
                int dx = int(imageRect_.left), dy = int(imageRect_.top);
                int dw = int(imageRect_.right - imageRect_.left), dh = int(imageRect_.bottom - imageRect_.top);
                if (sw == dw && sh == dh) {
                    blitDib1to1(hdc, dx, dy, dw, dh, snap->data(), sw, sh);
                    hasFrame = true;
                } else { // also covers a frame of a new size that arrived before the layout was updated
                    // Fast software resampling (AVX2 area/bilinear + up to 4 threads) instead of slow HALFTONE.
                    uint64_t s0 = profile_ ? net::nowUs() : 0;
                    scaledBuf_.resize(size_t(dw) * size_t(dh) * 4);
                    scaler_.resize(snap->data(), sw, sh, scaledBuf_.data(), dw, dh);
                    if (profile_) scaleMs = double(net::nowUs() - s0) / 1000.0;
                    blitDib1to1(hdc, dx, dy, dw, dh, scaledBuf_.data(), dw, dh);
                    hasFrame = true;
                }
            }
        }
        if (!hasFrame) {
            Graphics g(hdc);
            g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
            theme::drawText(g, L"Aguardando a primeira imagem do computador remoto…",
                            RectF(float(vr.left), float(vr.top), float(vr.right - vr.left), float(vr.bottom - vr.top)),
                            S(15), theme::col(theme::kTextDim), theme::F_REG, 1, 1, false);
            g.Flush();
        }

        RestoreDC(hdc, clipState);
        if (toast.right > toast.left) paintOverlay(hdc, toast);
    }

    if (!fullscreen_) {
        ensureChrome(hdc, W, H);
        if (chromeToolbarDC_) BitBlt(hdc, 0, 0, chromeW_, chromeTh_, chromeToolbarDC_, 0, 0, SRCCOPY);
        if (chromeStatusDC_) BitBlt(hdc, 0, H - chromeSh_, chromeW_, chromeSh_, chromeStatusDC_, 0, 0, SRCCOPY);
    }

    if (hasFrame) countRendered(serial, double(net::nowUs() - paintT0) / 1000.0, scaleMs);
}

// Statistics of new pictures shown (repaints of the same one do not count).
void ViewerWindow::countRendered(uint64_t serial, double paintMs, double scaleMs) {
    if (serial == lastSerial_) return;
    lastSerial_ = serial;
    {
        uint64_t now = net::nowMs();
        if (renderedWindowStart_ == 0) renderedWindowStart_ = now;
        ++renderedFramesWindow_;
        if (now - renderedWindowStart_ >= 1000) {
            renderedFps_ = double(renderedFramesWindow_) * 1000.0 / double(now - renderedWindowStart_);
            renderedFramesWindow_ = 0;
            renderedWindowStart_ = now;
            statusDirty_ = true;
        }
        if (profile_) {
            if (profileStart_ == 0) profileStart_ = now;
            ++profileFrames_;
            profilePaintMs_ += paintMs;
            profileScaleMs_ += scaleMs;
            if (now - profileStart_ >= 2000) {
                double secs = double(now - profileStart_) / 1000.0;
                wchar_t buf[256];
                swprintf(buf, 256, L"[cliente] recebidos %.1f fps | renderizados %.1f fps | paint %.2f ms | escala %.2f ms",
                         session_ ? session_->fps() : 0.0, double(profileFrames_) / secs,
                         profilePaintMs_ / double(profileFrames_), profileScaleMs_ / double(profileFrames_));
                appendLogFile(buf);
                profileStart_ = now;
                profileFrames_ = 0;
                profilePaintMs_ = 0.0;
                profileScaleMs_ = 0.0;
            }
        }
    }
}

// ------------------------------ Input / hooks ------------------------------

bool ViewerWindow::installHook() {
    if (hookInstalled_) return true;
    if (!hwnd_ || !session_ || !session_->isAlive()) return false;
    g_hookViewer = this;
    kbHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, viewerKbHookProc, hInst_, 0);
    if (!kbHook_) {
        g_hookViewer = nullptr;
        return false;
    }
    hookInstalled_ = true;
    return true;
}

void ViewerWindow::releaseRemoteKeys() {
    if (session_ && session_->isAlive()) {
        for (auto& kv : keysDown_) {
            session_->sendKey(kv.first, kv.second.scan, kv.second.flags & proto::KEY_EXTENDED);
        }
    }
    keysDown_.clear();
    localDownKeys_.clear();
}

void ViewerWindow::uninstallHook() {
    if (hookInstalled_) {
        releaseRemoteKeys();
        if (kbHook_) UnhookWindowsHookEx(kbHook_);
        kbHook_ = nullptr;
        hookInstalled_ = false;
    }
    if (g_hookViewer == this) g_hookViewer = nullptr;
}

void ViewerWindow::suspendHookForMenu() {
    hookSuspended_ = true;
    uninstallHook();
}

void ViewerWindow::resumeHookAfterMenu() {
    hookSuspended_ = false;
    if (hwnd_ && GetForegroundWindow() == hwnd_ && session_ && session_->isAlive()) installHook();
}

LRESULT ViewerWindow::onKeyHook(WPARAM wParam, const KBDLLHOOKSTRUCT& k) {
    bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
    if (!down && !up) return 0;
    if (!session_ || !session_->isAlive()) return 0;
    if (!hwnd_ || GetForegroundWindow() != hwnd_) return 0;

    uint16_t vk = uint16_t(k.vkCode & 0xFF);
    uint16_t scan = uint16_t(k.scanCode & 0xFF);
    bool ext = (k.flags & LLKHF_EXTENDED) != 0;
    uint32_t flags = ext ? uint32_t(proto::KEY_EXTENDED) : 0u;

    // Local hotkeys.
    if (vk == VK_F11) {
        if (down) {
            if (!localDownKeys_.count(vk)) {
                localDownKeys_.insert(vk);
                toggleFullscreen();
            }
        } else {
            localDownKeys_.erase(vk);
        }
        return 1;
    }
    if (vk == VK_END) {
        bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        if (down && ctrl && alt) {
            if (!localDownKeys_.count(vk)) {
                localDownKeys_.insert(vk);
                session_->sendSas();
                showToast(L"Ctrl+Alt+Del solicitado ao computador remoto…", 1, 3500);
            }
            return 1;
        }
        if (up && localDownKeys_.erase(vk)) return 1;
    }

    if (down) {
        // Auto-repeat is forwarded too: Windows never repeats injected keys by itself on the host.
        keysDown_[vk] = KeyInfo{ scan, flags };
        session_->sendKey(vk, scan, proto::KEY_DOWN | flags);
        return 1;
    }
    auto it = keysDown_.find(vk);
    if (it != keysDown_.end()) {
        session_->sendKey(vk, it->second.scan, it->second.flags);
        keysDown_.erase(it);
        return 1;
    }
    return localDownKeys_.count(vk) ? 1 : 0;
}

void ViewerWindow::toggleFullscreen() {
    if (fullscreen_) exitFullscreen();
    else enterFullscreen();
}

void ViewerWindow::enterFullscreen() {
    if (fullscreen_ || !hwnd_) return;
    savedPlacement_.length = sizeof(savedPlacement_);
    GetWindowPlacement(hwnd_, &savedPlacement_);
    savedStyle_ = GetWindowLongPtrW(hwnd_, GWL_STYLE);
    savedExStyle_ = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    wasFitBeforeFullscreen_ = fitMode_;
    fitMode_ = true;
    fullscreen_ = true;
    panX_ = panY_ = 0;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLongPtrW(hwnd_, GWL_STYLE, (savedStyle_ & ~(WS_OVERLAPPEDWINDOW | WS_HSCROLL | WS_VSCROLL)) | WS_POPUP | WS_VISIBLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, savedExStyle_ & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE));
    SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    computeLayout();
    barSince_ = 0;
    SetTimer(hwnd_, kBarTimer, 50, nullptr);
    showToast(L"Tela cheia — encoste o mouse no topo para ver as opções, ou F11 para sair", 1, 5000);
    invalidateAll();
}

void ViewerWindow::exitFullscreen() {
    if (!fullscreen_ || !hwnd_) return;
    KillTimer(hwnd_, kBarTimer);
    hideBar();
    fullscreen_ = false;
    SetWindowLongPtrW(hwnd_, GWL_STYLE, savedStyle_ | WS_VSCROLL | WS_HSCROLL);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, savedExStyle_);
    SetWindowPlacement(hwnd_, &savedPlacement_);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    fitMode_ = wasFitBeforeFullscreen_;
    panX_ = panY_ = 0;
    computeLayout();
    toolbarDirty_ = statusDirty_ = true;
    invalidateAll();
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
}

RECT ViewerWindow::barRect() const {
    RECT w{};
    GetWindowRect(hwnd_, &w);
    const int width = std::min(int(w.right - w.left), int(S(kBarW)));
    const int left = int(w.left) + (int(w.right - w.left) - width) / 2;
    return { left, w.top, left + width, w.top + int(S(kBarH)) };
}

// Runs on a timer while in full screen: the pointer can leave the bar without any message to this window.
void ViewerWindow::trackBar() {
    if (!fullscreen_ || closing_ || hookSuspended_) return; // hookSuspended_: a menu of the bar is open
    if (GetForegroundWindow() != hwnd_) { hideBar(); return; }
    const uint64_t now = net::nowMs();
    POINT pt{};
    GetCursorPos(&pt);
    RECT r = barRect();
    if (!barVisible_) {
        r.bottom = r.top + 2;
        if (dragging_ || !PtInRect(&r, pt)) barSince_ = 0;
        else if (barSince_ == 0) barSince_ = now;
        else if (now - barSince_ >= kBarShowMs) showBar();
        return;
    }
    if (!PtInRect(&r, pt)) setHoverButton(0);
    InflateRect(&r, int(S(12)), int(S(12)));
    if (PtInRect(&r, pt)) barSince_ = 0;
    else if (barSince_ == 0) barSince_ = now;
    else if (now - barSince_ >= kBarHideMs) { hideBar(); return; }
    if (toolbarDirty_ || now - barPaintedMs_ >= 1000) InvalidateRect(bar_, nullptr, FALSE);
}

void ViewerWindow::showBar() {
    if (!bar_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &ViewerWindow::barProc;
        wc.hInstance = hInst_;
        wc.lpszClassName = L"LinceDeskBar";
        RegisterClassExW(&wc); // fails harmlessly when already registered
        bar_ = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 16, 16,
                               hwnd_, nullptr, hInst_, this);
        if (!bar_) return;
    }
    barVisible_ = true;
    barSince_ = 0;
    layoutButtons();
    const RECT r = barRect();
    SetWindowPos(bar_, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(bar_, nullptr, FALSE);
    if (!overlayText().empty()) invalidateAll(); // the message moves out of the way
}

void ViewerWindow::hideBar() {
    barSince_ = 0;
    if (!barVisible_) return;
    barVisible_ = false;
    hoverButton_ = 0;
    if (bar_) ShowWindow(bar_, SW_HIDE);
    if (!overlayText().empty()) invalidateAll();
}

void ViewerWindow::paintBar(HDC hdc) {
    RECT rc{};
    GetClientRect(bar_, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return;
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(mem, bmp);
    {
        Graphics g(mem);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        paintToolbar(g, rc.right);
        Pen edge(theme::col(theme::kBorder), 1.0f);
        g.DrawLine(&edge, 0.5f, 0.0f, 0.5f, float(rc.bottom));
        g.DrawLine(&edge, float(rc.right) - 0.5f, 0.0f, float(rc.right) - 0.5f, float(rc.bottom));
        g.Flush();
    }
    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    toolbarDirty_ = false;
    barPaintedMs_ = net::nowMs();
}

LRESULT CALLBACK ViewerWindow::barProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams));
    auto* self = reinterpret_cast<ViewerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    auto buttonAt = [&](int x, int y) {
        for (auto& b : self->buttons_) if (x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) return b.id;
        return 0;
    };
    if (self) switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            self->paintBar(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            self->setHoverButton(buttonAt(sxFromLParam(lParam), syFromLParam(lParam)));
            return 0;
        case WM_LBUTTONDOWN:
            // Posted: some of these close the remote window, and this one with it.
            if (const int id = buttonAt(sxFromLParam(lParam), syFromLParam(lParam))) PostMessageW(self->hwnd_, WM_COMMAND, WPARAM(id), 0);
            return 0;
        case WM_SETCURSOR: {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            SetCursor(LoadCursorW(nullptr, buttonAt(pt.x, pt.y) ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

POINT ViewerWindow::menuPoint(int buttonId) const {
    POINT pt{ 0, 0 };
    for (auto& b : buttons_) if (b.id == buttonId) { pt.x = b.r.left; pt.y = b.r.bottom + 4; break; }
    ClientToScreen(fullscreen_ && bar_ ? bar_ : hwnd_, &pt);
    return pt;
}

void ViewerWindow::releaseRemoteCursor() {
    if (remoteCursor_ && remoteCursorOwned_) DestroyIcon(HICON(remoteCursor_));
    remoteCursor_ = nullptr;
    remoteCursorOwned_ = false;
}

bool ViewerWindow::overRemoteImage(int x, int y) const {
    const POINT pt{ x, y };
    return PtInRect(&imageRect_, pt) && PtInRect(&viewRect_, pt);
}

void ViewerWindow::applyRemoteCursor(const ClientCursor& c) {
    HCURSOR next = nullptr;
    bool owned = false;
    if (c.kind == proto::CURSOR_SYSTEM) {
        next = LoadCursorW(nullptr, MAKEINTRESOURCEW(c.systemId));
    } else if (c.kind == proto::CURSOR_CUSTOM) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = c.w;
        bi.bmiHeader.biHeight = -c.h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        ICONINFO ii{};
        ii.fIcon = FALSE;
        ii.xHotspot = DWORD(c.hotX);
        ii.yHotspot = DWORD(c.hotY);
        ii.hbmColor = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        const std::vector<uint8_t> mask(size_t((c.w + 15) / 16 * 2) * c.h, 0);
        ii.hbmMask = CreateBitmap(c.w, c.h, 1, 1, mask.data());
        if (ii.hbmColor && ii.hbmMask) {
            memcpy(bits, c.bgra.data(), c.bgra.size());
            next = HCURSOR(CreateIconIndirect(&ii));
            owned = next != nullptr;
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    HCURSOR old = remoteCursorOwned_ ? remoteCursor_ : nullptr;
    remoteCursor_ = next;
    remoteCursorOwned_ = owned;
    POINT pt{};
    GetCursorPos(&pt);
    const bool ours = WindowFromPoint(pt) == hwnd_;
    ScreenToClient(hwnd_, &pt);
    if (dragging_ || (ours && overRemoteImage(pt.x, pt.y))) SetCursor(next ? next : LoadCursorW(nullptr, IDC_ARROW));
    if (old) DestroyIcon(HICON(old));
}

void ViewerWindow::sendLocalClipboard() {
    clipboardPending_ = false;
    std::wstring text;
    if (!clipboardEnabled_ || !theme::getClipboardText(text)) return;
    if (hasIgnoreClipboard_ && text == ignoreClipboardText_) { hasIgnoreClipboard_ = false; return; }
    if (text == lastClipboardText_) return;
    lastClipboardText_ = text;
    hasIgnoreClipboard_ = false;
    if (session_ && session_->isAlive()) session_->sendClipboardUtf8(utf8(text));
}

void ViewerWindow::applyRemoteClipboard(const std::wstring& text) {
    if (text.empty() || !clipboardEnabled_) return;
    ignoreClipboardText_ = text;
    hasIgnoreClipboard_ = true;
    lastClipboardText_ = text;
    theme::setClipboardText(text);
}

void ViewerWindow::onFrame() {
    framePosted_ = false;
    int w = 0, h = 0, t = 0;
    VideoFrame f;
    if (!session_ || !session_->snapshotVideo(f)) return;
    w = f.w; h = f.h; t = f.target;
    f.data.reset(); // lets the receive thread reuse the buffer
    if (t >= 0 && t < int(info_.targets.size())) info_.currentTarget = t;
    bool resized = (w != frameW_ || h != frameH_);
    frameW_ = w;
    frameH_ = h;
    if (resized) {
        computeLayout();
        toolbarDirty_ = statusDirty_ = true;
        invalidateAll();
    } else if (video_.active()) {
        drawVideo();
    } else {
        InvalidateRect(hwnd_, &viewRect_, FALSE);
    }
}

void ViewerWindow::updateHover(int x, int y) {
    int id = 0;
    if (!fullscreen_ && y >= toolbarRect_.top && y < toolbarRect_.bottom) {
        for (auto& b : buttons_) {
            if (x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) { id = b.id; break; }
        }
    }
    setHoverButton(id);
}

void ViewerWindow::setHoverButton(int id) {
    if (hoverButton_ == id) return;
    hoverButton_ = id;
    toolbarDirty_ = true;
    if (fullscreen_) { if (bar_) InvalidateRect(bar_, nullptr, FALSE); }
    else if (hwnd_) InvalidateRect(hwnd_, &toolbarRect_, FALSE);
}

bool ViewerWindow::hitButton(int x, int y) const {
    if (fullscreen_) return false;
    for (auto& b : buttons_) {
        if (x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) return true;
    }
    return false;
}

void ViewerWindow::closeSession() {
    closing_ = true;
    if (reconnectCancel_) *reconnectCancel_ = true;
    uninstallHook();
    if (localDownMask_ && session_ && session_->isAlive()) {
        // The session is about to be closed, SendInput cleanup happens on the host when the connection drops.
    }
    localDownMask_ = 0;
    dragging_ = false;
    keysDown_.clear();
    localDownKeys_.clear();
    if (session_) session_->close();
}

void ViewerWindow::disconnectFlow() {
    if (closing_) return;
    closeSession();
    if (logFn_) logFn_(L"Sessão com " + (info_.hostName.empty() ? address_ : info_.hostName) + L" encerrada.");
    if (hwnd_) DestroyWindow(hwnd_);
}

void ViewerWindow::handleRemoteClosed(const std::wstring& reason) {
    if (closing_ || reconnecting_) return;
    if (session_ && session_->connectionLost()) {
        if (logFn_) logFn_(L"Conexão com " + (info_.hostName.empty() ? address_ : info_.hostName) + L" perdida; tentando reconectar.");
        startReconnect();
        return;
    }
    closeSession();
    std::wstring msg = L"A conexão com o computador remoto foi encerrada.\n\n" + reason;
    if (logFn_) logFn_(L"Conexão com " + (info_.hostName.empty() ? address_ : info_.hostName) + L" encerrada: " + reason);
    MessageBoxW(hwnd_, msg.c_str(), L"LinceDesk", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    if (hwnd_) DestroyWindow(hwnd_);
}

// Keeps the window (with the last image) and tries again in the background for up to two minutes.
void ViewerWindow::startReconnect() {
    uninstallHook();
    localDownMask_ = 0;
    dragging_ = false;
    if (GetCapture() == hwnd_) ReleaseCapture();
    transferText_.clear();
    session_->close();
    reconnecting_ = true;
    toolbarDirty_ = statusDirty_ = true;
    invalidateAll();

    auto cancel = std::make_shared<std::atomic<bool>>(false);
    reconnectCancel_ = cancel;
    // Detached: closing the window must not wait for a connection attempt. It only uses its own copies.
    std::thread([h = hwnd_, cancel, host = session_->host(), port = session_->port(), pass = session_->password()] {
        const uint64_t giveUp = net::nowMs() + 120000;
        auto res = std::make_unique<ReconnectResult>();
        for (int attempt = 0; !*cancel; ++attempt) {
            auto s = std::make_shared<ClientSession>();
            if (s->connectTo(host, port, pass, res->info, res->error, 4000)) {
                res->session = s;
                break;
            }
            if (!s->canRetry() || net::nowMs() >= giveUp) break;
            for (int waited = 0; waited < std::min(5000, 500 << std::min(attempt, 4)) && !*cancel; waited += 100) Sleep(100);
        }
        if (!*cancel && PostMessageW(h, kMsgClientReconnect, 0, reinterpret_cast<LPARAM>(res.get()))) res.release();
        else if (res->session) res->session->close();
    }).detach();
}

void ViewerWindow::finishReconnect(ReconnectResult& r) {
    if (closing_) {
        if (r.session) r.session->close();
        return;
    }
    reconnecting_ = false;
    reconnectCancel_.reset();
    if (!r.session) {
        closeSession();
        if (logFn_) logFn_(L"Não foi possível reconectar: " + r.error);
        MessageBoxW(hwnd_, (L"Não foi possível reconectar ao computador remoto.\n\n" + r.error).c_str(), L"LinceDesk",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        if (hwnd_) DestroyWindow(hwnd_);
        return;
    }
    const int target = info_.currentTarget;
    const bool sameMonitors = info_.targets.size() == r.info.targets.size();
    session_ = r.session;
    info_ = r.info;
    framePosted_ = false;
    startSession();
    if (sameMonitors && target != info_.currentTarget) session_->requestTarget(target);
    applyWantedFps();
    if (GetForegroundWindow() == hwnd_) installHook();
    showToast(L"Reconectado.", 1, 3500);
    if (logFn_) logFn_(L"Reconectado a " + (info_.hostName.empty() ? address_ : info_.hostName) + L".");
    computeLayout();
    toolbarDirty_ = statusDirty_ = true;
    invalidateAll();
}

void ViewerWindow::chooseMonitor() {
    if (!session_ || info_.targets.empty()) return;
    suspendHookForMenu();
    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < info_.targets.size(); ++i) {
        UINT flags = MF_STRING | (int(i) == info_.currentTarget ? MF_CHECKED : 0);
        AppendMenuW(menu, flags, UINT_PTR(i + 1), info_.targets[i].label.c_str());
    }
    const POINT pt = menuPoint(BTN_MONITOR);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    resumeHookAfterMenu();
    if (cmd >= 1 && cmd <= int(info_.targets.size())) {
        int idx = cmd - 1;
        if (idx != info_.currentTarget) {
            info_.currentTarget = idx;
            session_->requestTarget(idx);
            showToast(L"Trocando para " + shortTargetLabel(info_.targets[idx].label) + L"…", 1, 2500);
            layoutButtons();
            toolbarDirty_ = true;
            InvalidateRect(hwnd_, &toolbarRect_, FALSE);
        }
    }
}

// Called once per connection, while info_ still has the host's own rate.
void ViewerWindow::applyWantedFps() {
    hostFps_ = info_.fps;
    if (wantedFps_ && wantedFps_ != info_.fps && (info_.flags & proto::SF_SET_FPS)) session_->requestFps(wantedFps_);
}

void ViewerWindow::chooseFps() {
    if (!session_ || !session_->isAlive()) return;
    if (!(info_.flags & proto::SF_SET_FPS)) {
        showToast(L"Para mudar o fps por aqui, atualize o LinceDesk no computador remoto (beta10 ou mais novo).", 2, 6000);
        return;
    }
    static const int options[] = { 60, 30, 24, 15 };
    static const wchar_t* const hints[] = { L"mais fluido", L"mais detalhe durante o movimento", L"", L"rede lenta" };
    suspendHookForMenu();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (wantedFps_ == 0 ? MF_CHECKED : 0), 1, fmt(L"Usar o do computador remoto (%d fps)", hostFps_).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < 4; ++i) {
        std::wstring label = std::to_wstring(options[i]) + L" fps";
        if (*hints[i]) label += std::wstring(L" — ") + hints[i];
        AppendMenuW(menu, MF_STRING | (wantedFps_ == options[i] ? MF_CHECKED : 0), UINT_PTR(i + 2), label.c_str());
    }
    const POINT pt = menuPoint(BTN_FPS);
    SetForegroundWindow(hwnd_);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    resumeHookAfterMenu();
    if (cmd < 1) return;
    wantedFps_ = cmd == 1 ? 0 : options[cmd - 2];
    if (onFpsChange_) onFpsChange_(wantedFps_);
    const int fps = wantedFps_ ? wantedFps_ : hostFps_;
    if (session_ && fps != info_.fps) session_->requestFps(fps); // the button follows the host's answer
}

void ViewerWindow::sendFileFlow() {
    if (!session_ || !session_->isAlive()) return;
    suspendHookForMenu();
    std::wstring path;
    bool picked = theme::pickFileDialog(hwnd_, path);
    hookSuspended_ = false;
    if (picked) {
        std::wstring err;
        if (!session_->sendFile(path, err)) {
            showToast(L"Não foi possível enviar: " + err, 3, 6000);
        } else {
            showToast(L"Enviando " + path.substr(path.find_last_of(L"\\/") + 1) + L"…", 1, 3000);
        }
    }
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    if (GetForegroundWindow() == hwnd_ && session_ && session_->isAlive()) installHook();
}

void ViewerWindow::onToolbarClick(int id) {
    switch (id) {
        case BTN_MONITOR: chooseMonitor(); break;
        case BTN_FPS: chooseFps(); break;
        case BTN_FIT:
            fitMode_ = !fitMode_;
            panX_ = panY_ = 0;
            computeLayout();
            layoutButtons();
            toolbarDirty_ = statusDirty_ = true;
            invalidateAll();
            break;
        case BTN_FULL: toggleFullscreen(); break;
        case BTN_FILE: sendFileFlow(); break;
        case BTN_F11:
            if (!session_ || !session_->isAlive()) break;
            session_->sendKey(VK_F11, 0x57, proto::KEY_DOWN);
            session_->sendKey(VK_F11, 0x57, 0);
            showToast(L"F11 enviado ao computador remoto.", 1, 2000);
            break;
        case BTN_SAS:
            if (session_) session_->sendSas();
            showToast(L"Ctrl+Alt+Del solicitado ao computador remoto…", 1, 3500);
            break;
        case BTN_DISC: disconnectFlow(); break;
    }
}

void ViewerWindow::onMouseMove(int x, int y, WPARAM wParam) {
    if (!trackingMouse_) {
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
        TrackMouseEvent(&tme);
        trackingMouse_ = true;
    }
    bool inToolbar = !fullscreen_ && y >= toolbarRect_.top && y < toolbarRect_.bottom;
    if (!dragging_) updateHover(x, y);
    if (dragging_ && localDownMask_ != 0) {
        uint16_t nx, ny;
        if (mapPoint(x, y, true, nx, ny)) {
            lastNx_ = nx; lastNy_ = ny;
            session_->sendMouse(proto::MOUSE_MOVE, 0, 0, nx, ny);
        }
        return;
    }
    if (inToolbar) { inViewMouse_ = false; return; }
    uint16_t nx, ny;
    if (mapPoint(x, y, false, nx, ny)) {
        inViewMouse_ = true;
        lastNx_ = nx; lastNy_ = ny;
        session_->sendMouse(proto::MOUSE_MOVE, 0, 0, nx, ny);
    } else {
        inViewMouse_ = false;
    }
}

void ViewerWindow::onButtonDown(int btn, int x, int y) {
    uint32_t bit = 1u << btn;
    if (dragging_ && (localDownMask_ & bit)) return;
    uint16_t nx, ny;
    if (!mapPoint(x, y, false, nx, ny)) return;
    lastNx_ = nx; lastNy_ = ny;
    localDownMask_ |= bit;
    dragging_ = true;
    SetFocus(hwnd_);
    SetCapture(hwnd_);
    session_->sendMouse(proto::MOUSE_DOWN, uint8_t(btn), 0, nx, ny);
}

void ViewerWindow::onButtonUp(int btn, int x, int y) {
    uint32_t bit = 1u << btn;
    if (!(localDownMask_ & bit)) return;
    uint16_t nx, ny;
    if (mapPoint(x, y, true, nx, ny)) { lastNx_ = nx; lastNy_ = ny; }
    session_->sendMouse(proto::MOUSE_UP, uint8_t(btn), 0, lastNx_, lastNy_);
    localDownMask_ &= ~bit;
    if (localDownMask_ == 0 && dragging_) {
        dragging_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
    }
}

void ViewerWindow::onWheel(int delta, bool horizontal, int, int) {
    if (!session_) return;
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd_, &pt);
    if (!fullscreen_ && pt.y >= toolbarRect_.top && pt.y < toolbarRect_.bottom) return;
    uint16_t nx, ny;
    if (!mapPoint(pt.x, pt.y, false, nx, ny)) {
        if (dragging_) { if (!mapPoint(pt.x, pt.y, true, nx, ny)) return; }
        else return;
    }
    lastNx_ = nx; lastNy_ = ny;
    session_->sendMouse(horizontal ? proto::MOUSE_HWHEEL : proto::MOUSE_WHEEL, 0, delta, nx, ny);
}

// ------------------------------ Window proc ------------------------------

LRESULT ViewerWindow::proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            hwnd_ = hwnd;
            scale_ = float(theme::getWindowDpi(hwnd)) / 96.0f;
            profile_ = GetEnvironmentVariableW(L"LINCEDESK_PROFILE", nullptr, 0) > 0;
            setDarkTitleBar();
            AddClipboardFormatListener(hwnd);
            DragAcceptFiles(hwnd, TRUE);
            SetTimer(hwnd, 1, 250, nullptr);
            computeLayout();
            return 0;
        }
        case WM_DPICHANGED: {
            scale_ = float(HIWORD(wParam)) / 96.0f;
            toolbarDirty_ = statusDirty_ = true;
            RECT* suggested = reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            computeLayout();
            invalidateAll();
            return 0;
        }
        case WM_SIZE: {
            computeLayout();
            toolbarDirty_ = statusDirty_ = true;
            drawVideo();
            // Paint now: WM_PAINT is starved while the border is being dragged.
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = int(S(900));
            mmi->ptMinTrackSize.y = int(S(580));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            paint(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_TIMER: {
            if (wParam == kBarTimer) { trackBar(); return 0; }
            if (wParam == 1) {
                uint64_t now = net::nowMs();
                if (!toastText_.empty() && now >= toastUntil_) {
                    toastText_.clear();
                    statusDirty_ = true;
                    if (fullscreen_) invalidateAll();
                }
                if (fullscreen_) break;
                // Refresh cached chrome: status bar 4x/s (fps, mbps, toast timer) and toolbar 1x/s (latency).
                statusDirty_ = true;
                static int tick = 0;
                if ((++tick % 4) == 0) toolbarDirty_ = true;
                if (toolbarDirty_) InvalidateRect(hwnd, &toolbarRect_, FALSE);
                InvalidateRect(hwnd, &statusRect_, FALSE);
            }
            return 0;
        }
        case WM_COMMAND: // buttons of the full screen bar
            if (HIWORD(wParam) == 0 && lParam == 0 && !closing_) onToolbarClick(int(LOWORD(wParam)));
            return 0;
        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE) {
                uninstallHook();
            } else {
                if (!hookSuspended_ && hwnd == hwnd_) installHook();
                if (clipboardPending_ && !closing_) sendLocalClipboard();
            }
            return 0;
        }
        case kMsgClientFrame:
            onFrame();
            return 0;
        case kMsgClientClipboard: {
            auto* p = reinterpret_cast<std::wstring*>(lParam);
            std::wstring text = *p;
            delete p;
            if (!closing_) applyRemoteClipboard(text);
            return 0;
        }
        case kMsgClientClosed: {
            auto* p = reinterpret_cast<std::wstring*>(lParam);
            std::wstring reason = *p;
            delete p;
            handleRemoteClosed(reason);
            return 0;
        }
        case kMsgClientCursor: {
            std::unique_ptr<ClientCursor> c(reinterpret_cast<ClientCursor*>(lParam));
            if (!closing_) applyRemoteCursor(*c);
            return 0;
        }
        case kMsgClientReconnect: {
            std::unique_ptr<ReconnectResult> r(reinterpret_cast<ReconnectResult*>(lParam));
            finishReconnect(*r);
            return 0;
        }
        case kMsgClientSessionInfo: {
            std::unique_ptr<ClientSessionInfo> i(reinterpret_cast<ClientSessionInfo*>(lParam));
            if (closing_) return 0;
            const bool fpsOnly = i->fps != info_.fps;
            info_ = *i;
            if (fpsOnly) showToast(L"Transmissão em " + std::to_wstring(info_.fps) + L" fps.", 1, 2500);
            else showToast(L"A tela do computador remoto mudou; imagem reajustada.", 1, 3500);
            computeLayout();
            toolbarDirty_ = true;
            invalidateAll();
            return 0;
        }
        case kMsgClientNotice: {
            auto* p = reinterpret_cast<std::wstring*>(lParam);
            std::wstring text = *p;
            delete p;
            if (!closing_) { showToast(text, 2, 7000); if (logFn_) logFn_(text); }
            return 0;
        }
        case kMsgClientTransfer: {
            auto* p = reinterpret_cast<ClientTransferEvent*>(lParam);
            ClientTransferEvent ev = *p;
            delete p;
            if (closing_) return 0;
            if (ev.done) {
                transferText_.clear();
                if (!ev.text.empty()) showToast(ev.text, ev.failed ? 3 : 1, 7000);
                if (logFn_) logFn_(ev.text);
            } else {
                int pct = ev.total > 0 ? int((ev.cur * 100) / ev.total) : 0;
                std::wstring nm = ev.name.size() > 34 ? theme::ellipsize(ev.name, 34) : ev.name;
                transferText_ = (ev.outgoing ? L"Enviando " : L"Recebendo ") + nm + L"  " + std::to_wstring(pct) +
                                L"%  (" + formatBytes(ev.cur) + L" / " + formatBytes(ev.total) + L")";
            }
            statusDirty_ = true;
            if (!fullscreen_) InvalidateRect(hwnd, &statusRect_, FALSE);
            return 0;
        }
        case WM_CLIPBOARDUPDATE: {
            if (closing_) return 0;
            // What is copied in other programs only leaves this PC when the user goes back to the remote window.
            if (GetForegroundWindow() == hwnd) sendLocalClipboard();
            else clipboardPending_ = true;
            return 0;
        }
        case WM_DROPFILES: {
            HDROP hd = reinterpret_cast<HDROP>(wParam);
            UINT count = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                wchar_t path[2048];
                if (DragQueryFileW(hd, i, path, 2048)) {
                    std::wstring err;
                    if (!session_->sendFile(path, err)) {
                        wchar_t* fn = PathFindFileNameW(path);
                        showToast(L"Não foi possível enviar " + std::wstring(fn) + L": " + err, 3, 6000);
                    }
                }
            }
            DragFinish(hd);
            return 0;
        }
        case WM_HSCROLL:
        case WM_VSCROLL: {
            bool horizontal = (msg == WM_HSCROLL);
            if (fitMode_) return 0;
            int maxScroll = horizontal ? maxScrollX_ : maxScrollY_;
            if (maxScroll <= 0) return 0;
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_ALL;
            GetScrollInfo(hwnd, horizontal ? SB_HORZ : SB_VERT, &si);
            int pos = horizontal ? panX_ : panY_;
            switch (LOWORD(wParam)) {
                case SB_LINELEFT: pos -= 48; break;
                case SB_LINERIGHT: pos += 48; break;
                case SB_PAGELEFT: pos -= int(si.nPage); break;
                case SB_PAGERIGHT: pos += int(si.nPage); break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION: pos = si.nTrackPos; break;
                case SB_LEFT: pos = 0; break;
                case SB_RIGHT: pos = maxScroll; break;
                default: return 0;
            }
            pos = std::clamp(pos, 0, maxScroll);
            if (horizontal) panX_ = pos; else panY_ = pos;
            computeLayout();
            invalidateAll();
            return 0;
        }
        case WM_MOUSEMOVE:
            onMouseMove(sxFromLParam(lParam), syFromLParam(lParam), wParam);
            return 0;
        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            inViewMouse_ = false;
            setHoverButton(0);
            return 0;
        case WM_LBUTTONDOWN: {
            int x = sxFromLParam(lParam), y = syFromLParam(lParam);
            if (!fullscreen_ && y >= toolbarRect_.top && y < toolbarRect_.bottom) {
                for (auto& b : buttons_) {
                    if (x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) {
                        onToolbarClick(b.id);
                        return 0;
                    }
                }
                return 0;
            }
            onButtonDown(proto::BTN_LEFT, x, y);
            return 0;
        }
        case WM_LBUTTONUP:
            if (dragging_) onButtonUp(proto::BTN_LEFT, sxFromLParam(lParam), syFromLParam(lParam));
            return 0;
        case WM_RBUTTONDOWN: {
            int x = sxFromLParam(lParam), y = syFromLParam(lParam);
            if (!fullscreen_ && y < toolbarRect_.bottom) return 0;
            onButtonDown(proto::BTN_RIGHT, x, y);
            return 0;
        }
        case WM_RBUTTONUP:
            if (localDownMask_ & (1u << proto::BTN_RIGHT)) onButtonUp(proto::BTN_RIGHT, sxFromLParam(lParam), syFromLParam(lParam));
            return 0;
        case WM_MBUTTONDOWN: {
            int x = sxFromLParam(lParam), y = syFromLParam(lParam);
            if (!fullscreen_ && y < toolbarRect_.bottom) return 0;
            onButtonDown(proto::BTN_MIDDLE, x, y);
            return 0;
        }
        case WM_MBUTTONUP:
            if (localDownMask_ & (1u << proto::BTN_MIDDLE)) onButtonUp(proto::BTN_MIDDLE, sxFromLParam(lParam), syFromLParam(lParam));
            return 0;
        case WM_XBUTTONDOWN: {
            int x = sxFromLParam(lParam), y = syFromLParam(lParam);
            if (!fullscreen_ && y < toolbarRect_.bottom) return 0;
            int btn = (HIWORD(wParam) == XBUTTON1) ? proto::BTN_X1 : proto::BTN_X2;
            onButtonDown(btn, x, y);
            return 0;
        }
        case WM_XBUTTONUP: {
            int btn = (HIWORD(wParam) == XBUTTON1) ? proto::BTN_X1 : proto::BTN_X2;
            if (localDownMask_ & (1u << btn)) onButtonUp(btn, sxFromLParam(lParam), syFromLParam(lParam));
            return 0;
        }
        case WM_CAPTURECHANGED: {
            if (localDownMask_ && session_ && session_->isAlive()) {
                for (int b = 0; b < 5; ++b) {
                    if (localDownMask_ & (1u << b)) session_->sendMouse(proto::MOUSE_UP, uint8_t(b), 0, lastNx_, lastNy_);
                }
            }
            localDownMask_ = 0;
            dragging_ = false;
            return 0;
        }
        case WM_MOUSEWHEEL:
            onWheel(int(short(HIWORD(wParam))), false, 0, 0);
            return 0;
        case WM_MOUSEHWHEEL:
            onWheel(int(short(HIWORD(wParam))), true, 0, 0);
            return 0;
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                bool hand = !fullscreen_ && hitButton(pt.x, pt.y);
                if (!hand && remoteCursor_ && overRemoteImage(pt.x, pt.y)) SetCursor(remoteCursor_);
                else SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            disconnectFlow();
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, 1);
            KillTimer(hwnd, kBarTimer);
            barVisible_ = false;
            if (bar_) { DestroyWindow(bar_); bar_ = nullptr; }
            releaseChrome();
            video_.destroy();
            RemoveClipboardFormatListener(hwnd);
            DragAcceptFiles(hwnd, FALSE);
            return 0;
        case WM_NCDESTROY: {
            if (hookInstalled_) uninstallHook();
            closeSession();
            // Drain queued callback payloads for this window so they do not leak.
            MSG m;
            while (PeekMessageW(&m, hwnd, kMsgClientFrame, kMsgClientReconnect, PM_REMOVE)) {
                if (m.message == kMsgClientClipboard || m.message == kMsgClientClosed || m.message == kMsgClientNotice)
                    delete reinterpret_cast<std::wstring*>(m.lParam);
                else if (m.message == kMsgClientTransfer)
                    delete reinterpret_cast<ClientTransferEvent*>(m.lParam);
                else if (m.message == kMsgClientCursor)
                    delete reinterpret_cast<ClientCursor*>(m.lParam);
                else if (m.message == kMsgClientSessionInfo)
                    delete reinterpret_cast<ClientSessionInfo*>(m.lParam);
                else if (m.message == kMsgClientReconnect)
                    delete reinterpret_cast<ReconnectResult*>(m.lParam); // ~ClientSession closes the connection
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
            if (owner_) PostMessageW(owner_, kMsgViewerClosed, 0, 0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
