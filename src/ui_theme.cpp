#include "ui_theme.h"
#include "protocol.h"
#include <commdlg.h>
#include <algorithm>
#include <iterator>

namespace theme {

using namespace Gdiplus;

void fillRound(Graphics& g, const RectF& r, float radius, const Color& c) {
    GraphicsPath path;
    float d = radius * 2.0f;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    if (d <= 0.5f) { SolidBrush b(c); g.FillRectangle(&b, r); return; }
    path.AddArc(r.X, r.Y, d, d, 180, 90);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    path.CloseFigure();
    SolidBrush b(c);
    g.FillPath(&b, &path);
}

void drawRound(Graphics& g, const RectF& r, float radius, const Color& c, float width) {
    GraphicsPath path;
    float d = radius * 2.0f;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    if (d <= 0.5f) {
        Pen p(c, width);
        g.DrawRectangle(&p, r);
        return;
    }
    path.AddArc(r.X, r.Y, d, d, 180, 90);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    path.CloseFigure();
    Pen p(c, width);
    g.DrawPath(&p, &path);
}

void fillCircle(Graphics& g, float cx, float cy, float radius, const Color& c) {
    SolidBrush b(c);
    g.FillEllipse(&b, cx - radius, cy - radius, radius * 2, radius * 2);
}

void fillGradientRound(Graphics& g, const RectF& r, float radius, const Color& c1, const Color& c2, float angleDeg) {
    GraphicsPath path;
    float d = radius * 2.0f;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    if (d <= 0.5f) path.AddRectangle(r);
    else {
        path.AddArc(r.X, r.Y, d, d, 180, 90);
        path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
        path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
        path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
        path.CloseFigure();
    }
    // LinearGradientBrush needs integer points; use a slightly padded rect.
    RectF rr(r.X, r.Y, r.Width, r.Height);
    LinearGradientBrush brush(rr, c1, c2, angleDeg);
    g.FillPath(&brush, &path);
}

void drawText(Graphics& g, const std::wstring& text, const RectF& rect, float px,
              const Color& color, int style, int align, int valign, bool ellipsis, const wchar_t* family) {
    if (text.empty() || px <= 0.5f) return;
    Font font(family, px, style, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(align == 0 ? StringAlignmentNear : (align == 1 ? StringAlignmentCenter : StringAlignmentFar));
    sf.SetLineAlignment(valign == 0 ? StringAlignmentNear : (valign == 1 ? StringAlignmentCenter : StringAlignmentFar));
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    if (ellipsis) sf.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush brush(color);
    g.DrawString(text.c_str(), -1, &font, rect, &sf, &brush);
}

void drawGlyph(Graphics& g, wchar_t glyph, const RectF& rect, float px, const Color& color, int align, int valign) {
    std::wstring s(1, glyph);
    drawText(g, s, rect, px, color, F_REG, align, valign, false, L"Segoe MDL2 Assets");
}

float measureTextWidth(Graphics& g, const std::wstring& text, float px, int style, const wchar_t* family) {
    Font font(family, px, style, UnitPixel);
    StringFormat sf;
    sf.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    RectF layout(0, 0, 10000, 1000);
    RectF bounds;
    g.MeasureString(text.c_str(), -1, &font, layout, &sf, &bounds);
    return bounds.Width;
}

bool getClipboardText(std::wstring& out) {
    out.clear();
    for (int i = 0; i < 8; ++i) {
        if (OpenClipboard(nullptr)) {
            // Password managers mark what they copy; that never leaves this PC.
            static const UINT fmtIgnore = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");
            static const UINT fmtExclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
            static const UINT fmtHistory = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
            bool isPrivate = IsClipboardFormatAvailable(fmtIgnore) || IsClipboardFormatAvailable(fmtExclude);
            if (HANDLE hh = GetClipboardData(fmtHistory)) {
                const void* v = GlobalSize(hh) >= sizeof(DWORD) ? GlobalLock(hh) : nullptr;
                if (v) { isPrivate = isPrivate || *static_cast<const DWORD*>(v) == 0; GlobalUnlock(hh); }
            }
            if (isPrivate) { CloseClipboard(); return false; }
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h) {
                const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
                if (p) {
                    size_t maxChars = proto::kMaxClipboard / 2;
                    size_t n = wcsnlen(p, maxChars);
                    out.assign(p, n);
                    GlobalUnlock(h);
                }
            }
            CloseClipboard();
            return !out.empty();
        }
        Sleep(12);
    }
    return false;
}

bool setClipboardText(const std::wstring& text) {
    for (int i = 0; i < 8; ++i) {
        if (OpenClipboard(nullptr)) {
            EmptyClipboard();
            size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!mem) { CloseClipboard(); return false; }
            void* p = GlobalLock(mem);
            if (!p) { GlobalFree(mem); CloseClipboard(); return false; }
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) { GlobalFree(mem); CloseClipboard(); return false; }
            CloseClipboard();
            return true;
        }
        Sleep(12);
    }
    return false;
}

bool pickFileDialog(HWND owner, std::wstring& path) {
    wchar_t buf[2048] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = DWORD(std::size(buf));
    ofn.lpstrFilter = L"Todos os arquivos\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrTitle = L"Escolha um arquivo para enviar";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    path = buf;
    return true;
}

bool ensureFirewallRule(uint16_t port, FirewallScope scope, std::wstring& message, const std::wstring& serviceExe) {
    const bool svc = !serviceExe.empty();
    std::wstring rule = svc ? kServiceFirewallRule : L"LinceDesk-TCP-" + std::to_wstring(port);
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring netsh = L"\"" + std::wstring(sys) + L"\\netsh.exe\"";
    const wchar_t* limits = scope == FirewallScope::PrivateLan ? L" profile=private,domain remoteip=LocalSubnet"
                          : scope == FirewallScope::AnyLan     ? L" profile=any remoteip=LocalSubnet"
                                                               : L" profile=any remoteip=any";
    std::wstring inner = netsh + L" advfirewall firewall delete rule name=" + rule +
                         L" >nul 2>&1 & " + netsh + L" advfirewall firewall add rule name=" + rule +
                         L" dir=in action=allow protocol=TCP" + (svc ? L"" : L" localport=" + std::to_wstring(port)) +
                         L" program=\"" + (svc ? serviceExe : getExePath()) + L"\"" + limits + L" enable=yes";
    DWORD ec = 1;
    if (!runElevatedAndWait(L"cmd.exe", L"/c \"" + inner + L"\"", ec)) {
        message = L"Operação cancelada ou sem permissão de administrador.";
        return false;
    }
    if (ec == 0) {
        message = L"Firewall liberado para o LinceDesk na porta TCP " + std::to_wstring(port) + L".";
        if (scope == FirewallScope::PrivateLan) message += L" Se não conectar, confira se a rede está como Privada no Windows.";
        return true;
    }
    message = L"Não foi possível liberar o firewall (código " + std::to_wstring(ec) + L").";
    return false;
}

const wchar_t* monoFont() {
    static const wchar_t* const name = [] {
        for (const wchar_t* f : { L"JetBrains Mono", L"Cascadia Mono" })
            if (FontFamily(f).IsAvailable()) return f;
        return L"Consolas";
    }();
    return name;
}

void applyTitleBar(HWND hwnd) {
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    typedef HRESULT (WINAPI *DwmSetWindowAttributeFn)(HWND, DWORD, LPCVOID, DWORD);
    auto fn = reinterpret_cast<DwmSetWindowAttributeFn>(reinterpret_cast<void*>(GetProcAddress(dwm, "DwmSetWindowAttribute")));
    if (fn) {
        const BOOL dark = TRUE;
        const COLORREF caption = rgb(kBgDeep);
        fn(hwnd, 20, &dark, sizeof(dark));
        fn(hwnd, 19, &dark, sizeof(dark));       // same attribute before Windows 10 20H1
        fn(hwnd, 35, &caption, sizeof(caption)); // DWMWA_CAPTION_COLOR
    }
    FreeLibrary(dwm);
}

void enableDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        typedef BOOL (WINAPI *SetProcessDpiAwarenessContextFn)(HANDLE);
        auto fn = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4
            if (fn(reinterpret_cast<HANDLE>(intptr_t(-4)))) return;
        }
    }
    SetProcessDPIAware();
}

UINT getWindowDpi(HWND hwnd) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow")));
        if (fn) {
            UINT d = fn(hwnd);
            if (d >= 72) return d;
        }
    }
    HDC dc = GetDC(hwnd);
    UINT d = dc ? UINT(GetDeviceCaps(dc, LOGPIXELSX)) : 96;
    if (dc) ReleaseDC(hwnd, dc);
    return d >= 72 ? d : 96;
}

std::wstring ellipsize(const std::wstring& s, size_t maxChars) {
    if (s.size() <= maxChars) return s;
    return s.substr(0, maxChars - 1) + L"…";
}

} // namespace theme
