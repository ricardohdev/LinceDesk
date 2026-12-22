#pragma once
#include "common.h"
#include <objidl.h>
#include <gdiplus.h>
#include <string>

namespace theme {

inline COLORREF rgb(uint32_t hex) { return RGB((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF); }
inline Gdiplus::Color col(uint32_t hex, BYTE a = 255) {
    return Gdiplus::Color(a, (hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
}

// Brand palette. Blue is for what the user can act on (buttons, focus, selection, links);
// mint only says that something is active or protected. No gradients or glows on controls.
constexpr uint32_t kPrimary = 0x3B9EFF;
constexpr uint32_t kPrimaryHi = 0x66B5FF;   // hover
constexpr uint32_t kPrimaryText = 0x8CC7FF; // links and highlighted data on dark surfaces
constexpr uint32_t kPrimaryBg = 0x17335A;   // selected item
constexpr uint32_t kOnPrimary = 0x070C16;   // text over kPrimary (7:1; white would be under 3:1)
constexpr uint32_t kAccentText = 0x7FE7D9;
constexpr uint32_t kBgDeep = 0x070C16;
constexpr uint32_t kBg = kBgDeep;
constexpr uint32_t kPanel = 0x111B2E;
constexpr uint32_t kPanelHi = 0x17243B;
constexpr uint32_t kField = kPanel;
constexpr uint32_t kBorder = 0x263957;
constexpr uint32_t kBorderSoft = 0x18263D;
constexpr uint32_t kText = 0xFFFFFF;
constexpr uint32_t kTextDim = 0x9FB0C8;
constexpr uint32_t kTextMute = 0x7F93AE;
constexpr uint32_t kAccent = 0x2DD4BF;
constexpr uint32_t kAccentDark = 0x0B3B3A;
constexpr uint32_t kSuccess = kAccent;
constexpr uint32_t kSuccessBg = 0x0D2E2A;
constexpr uint32_t kWarn = 0xFBBF24;
constexpr uint32_t kWarnBg = 0x33270D;
constexpr uint32_t kError = 0xF87171;
constexpr uint32_t kErrorBg = 0x35161B;
constexpr uint32_t kOrange = 0xFB923C;
constexpr uint32_t kSidebar = kPanel;

constexpr int F_REG = 0;
constexpr int F_BOLD = 1;
constexpr int F_ITALIC = 2;

void fillRound(Gdiplus::Graphics& g, const Gdiplus::RectF& r, float radius, const Gdiplus::Color& c);
void drawRound(Gdiplus::Graphics& g, const Gdiplus::RectF& r, float radius, const Gdiplus::Color& c, float width = 1.0f);
void fillCircle(Gdiplus::Graphics& g, float cx, float cy, float radius, const Gdiplus::Color& c);
void fillGradientRound(Gdiplus::Graphics& g, const Gdiplus::RectF& r, float radius,
                       const Gdiplus::Color& c1, const Gdiplus::Color& c2, float angleDeg = 0.0f);
void drawText(Gdiplus::Graphics& g, const std::wstring& text, const Gdiplus::RectF& rect, float px,
              const Gdiplus::Color& color, int style = F_REG, int align = 0, int valign = 0,
              bool ellipsis = true, const wchar_t* family = L"Segoe UI");
void drawGlyph(Gdiplus::Graphics& g, wchar_t glyph, const Gdiplus::RectF& rect, float px,
               const Gdiplus::Color& color, int align = 1, int valign = 1);
float measureTextWidth(Gdiplus::Graphics& g, const std::wstring& text, float px, int style = F_REG,
                       const wchar_t* family = L"Segoe UI");

// Fixed-width family for addresses, ports and passwords: JetBrains Mono when installed, else what Windows ships.
const wchar_t* monoFont();

bool getClipboardText(std::wstring& out);
bool setClipboardText(const std::wstring& text);
bool pickFileDialog(HWND owner, std::wstring& path);
enum class FirewallScope { PrivateLan, AnyLan, Anywhere };
// Allows inbound TCP on port for this executable only (UAC prompt). With serviceExe the rule is the service's own,
// for that program on any port.
bool ensureFirewallRule(uint16_t port, FirewallScope scope, std::wstring& message, const std::wstring& serviceExe = L"");
constexpr const wchar_t* kServiceFirewallRule = L"LinceDesk-Servico";
void enableDpiAwareness();
void applyTitleBar(HWND hwnd); // dark caption in the brand color (Windows 11; just dark on Windows 10)
UINT getWindowDpi(HWND hwnd);
std::wstring ellipsize(const std::wstring& s, size_t maxChars);

} // namespace theme
