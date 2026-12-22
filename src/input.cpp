#include "input.h"
#include "desktop.h"
#include "protocol.h"
#include <algorithm>
#include <cstdlib>

namespace input {

static constexpr ULONG_PTR kInjectTag = 0x4C44494E; // "LDIN"
static HHOOK g_kbHook = nullptr;
static HHOOK g_mouseHook = nullptr;
static HWND g_notify = nullptr;

static bool clientToScreenPoint(uint16_t nx, uint16_t ny, const RECT& target, int& sx, int& sy) {
    int tw = int(target.right - target.left);
    int th = int(target.bottom - target.top);
    if (tw <= 1 || th <= 1) return false;
    sx = target.left + int((int64_t(nx) * (tw - 1) + 32767) / 65535);
    sy = target.top + int((int64_t(ny) * (th - 1) + 32767) / 65535);
    sx = std::clamp(sx, int(target.left), int(target.right - 1));
    sy = std::clamp(sy, int(target.top), int(target.bottom - 1));
    return true;
}

static void toVirtualAbsolute(int sx, int sy, LONG& ax, LONG& ay) {
    int vl = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vt = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = std::max(2, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    int vh = std::max(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    sx = std::clamp(sx, vl, vl + vw - 1);
    sy = std::clamp(sy, vt, vt + vh - 1);
    ax = LONG((int64_t(sx - vl) * 65535 + (vw - 1) / 2) / (vw - 1));
    ay = LONG((int64_t(sy - vt) * 65535 + (vh - 1) / 2) / (vh - 1));
}

static bool sendMouseInput(const INPUT& in) {
    return SendInput(1, const_cast<INPUT*>(&in), sizeof(INPUT)) == 1;
}

bool injectMouse(uint8_t action, uint8_t button, int32_t wheelData, uint16_t nx, uint16_t ny, const RECT& target) {
    int sx, sy;
    if (!clientToScreenPoint(nx, ny, target, sx, sy)) return false;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwExtraInfo = kInjectTag;
    LONG ax = 0, ay = 0;
    toVirtualAbsolute(sx, sy, ax, ay);
    in.mi.dx = ax;
    in.mi.dy = ay;
    switch (action) {
        case proto::MOUSE_MOVE:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            return sendMouseInput(in);
        case proto::MOUSE_DOWN:
        case proto::MOUSE_UP: {
            bool down = action == proto::MOUSE_DOWN;
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            switch (button) {
                case proto::BTN_LEFT:   in.mi.dwFlags |= down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
                case proto::BTN_RIGHT:  in.mi.dwFlags |= down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
                case proto::BTN_MIDDLE: in.mi.dwFlags |= down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
                case proto::BTN_X1:     in.mi.dwFlags |= down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON1; break;
                case proto::BTN_X2:     in.mi.dwFlags |= down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON2; break;
                default: return false;
            }
            return sendMouseInput(in);
        }
        case proto::MOUSE_WHEEL:
            in.mi.dwFlags = MOUSEEVENTF_WHEEL | MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            in.mi.mouseData = DWORD(wheelData);
            return sendMouseInput(in);
        case proto::MOUSE_HWHEEL:
            in.mi.dwFlags = MOUSEEVENTF_HWHEEL | MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            in.mi.mouseData = DWORD(wheelData);
            return sendMouseInput(in);
        default:
            return false;
    }
}

bool injectKey(uint16_t vk, uint16_t scan, uint32_t flags) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = scan;
    in.ki.dwExtraInfo = kInjectTag;
    DWORD f = 0;
    if (flags & proto::KEY_EXTENDED) f |= KEYEVENTF_EXTENDEDKEY;
    if (!(flags & proto::KEY_DOWN)) f |= KEYEVENTF_KEYUP;
    if (vk == 0 && scan != 0) {
        f |= KEYEVENTF_SCANCODE;
    }
    in.ki.dwFlags = f;
    return SendInput(1, &in, sizeof(INPUT)) == 1;
}

// Mandatory integrity level of a process token, or -1 when it cannot be read.
static int integrityLevel(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return -1;
    alignas(TOKEN_MANDATORY_LABEL) uint8_t buf[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    DWORD got = 0;
    int level = -1;
    if (GetTokenInformation(token, TokenIntegrityLevel, buf, sizeof(buf), &got)) {
        PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf)->Label.Sid;
        level = int(*GetSidSubAuthority(sid, DWORD(*GetSidSubAuthorityCount(sid) - 1)));
    }
    CloseHandle(token);
    return level;
}

bool hasMoreRights(DWORD pid) {
    static const int mine = integrityLevel(GetCurrentProcess());
    if (mine < 0 || mine >= int(SECURITY_MANDATORY_SYSTEM_RID)) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    SetLastError(ERROR_SUCCESS);
    const int theirs = integrityLevel(process);
    // A program without rights may not even read the token of one that has them.
    const bool more = theirs < 0 ? GetLastError() == ERROR_ACCESS_DENIED : theirs > mine;
    CloseHandle(process);
    return more;
}

Blocked inputBlocked() {
    if (desktop::following()) return Blocked::No; // the service agent reaches every desktop and window
    if (!desktop::inputOnUserDesktop()) return Blocked::SecureDesktop;
    DWORD pid = 0;
    HWND front = GetForegroundWindow();
    if (!front || !GetWindowThreadProcessId(front, &pid) || !pid) return Blocked::No;
    return hasMoreRights(pid) ? Blocked::AdminWindow : Blocked::No;
}

typedef void (WINAPI *SendSASFn)(BOOL);
bool sendSas() {
    DWORD policy = 0, size = sizeof(policy); // bit 0: services, bit 1: UIAccess programs
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
                 L"SoftwareSASGeneration", RRF_RT_REG_DWORD, nullptr, &policy, &size);
    const bool agent = desktop::following(); // SYSTEM: counts as a service
    if (!(policy & (agent ? 1 : 2))) return false;
    HANDLE token = nullptr;
    DWORD uiAccess = 0, got = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        GetTokenInformation(token, TokenUIAccess, &uiAccess, sizeof(uiAccess), &got);
        CloseHandle(token);
    }
    if (!uiAccess && !agent) return false;
    HMODULE mod = LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return false;
    auto fn = reinterpret_cast<SendSASFn>(reinterpret_cast<void*>(GetProcAddress(mod, "SendSAS")));
    if (fn) fn(agent ? FALSE : TRUE);
    FreeLibrary(mod);
    return fn != nullptr;
}

static LRESULT CALLBACK kbHookProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        if (!(k->flags & LLKHF_INJECTED)) {
            bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            if (down && k->vkCode == VK_F12) {
                bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                if (ctrl && alt) {
                    if (g_notify) PostMessageW(g_notify, kMsgBlockerEmergency, 0, 0);
                    return 1;
                }
            }
            return 1; // block physical local keyboard
        }
    }
    return CallNextHookEx(g_kbHook, code, wParam, lParam);
}

static LRESULT CALLBACK mouseHookProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        auto* m = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
        if (!(m->flags & LLMHF_INJECTED)) {
            return 1; // block physical local mouse
        }
    }
    return CallNextHookEx(g_mouseHook, code, wParam, lParam);
}

bool installInputBlocker(HWND notifyWindow) {
    if (g_kbHook && g_mouseHook) { g_notify = notifyWindow; return true; }
    g_notify = notifyWindow;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    g_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, kbHookProc, hInst, 0);
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseHookProc, hInst, 0);
    if (!g_kbHook || !g_mouseHook) {
        if (g_kbHook) { UnhookWindowsHookEx(g_kbHook); g_kbHook = nullptr; }
        if (g_mouseHook) { UnhookWindowsHookEx(g_mouseHook); g_mouseHook = nullptr; }
        return false;
    }
    return true;
}

void uninstallInputBlocker() {
    if (g_kbHook) { UnhookWindowsHookEx(g_kbHook); g_kbHook = nullptr; }
    if (g_mouseHook) { UnhookWindowsHookEx(g_mouseHook); g_mouseHook = nullptr; }
}

bool inputBlockerInstalled() {
    return g_kbHook != nullptr && g_mouseHook != nullptr;
}

} // namespace input
