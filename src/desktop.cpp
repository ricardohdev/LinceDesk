#include "desktop.h"
#include "common.h"
#include <wtsapi32.h>
#include <atomic>
#include <cwchar>

namespace desktop {
namespace {
std::atomic<bool> g_follow{false};
thread_local HDESK t_desk = nullptr; // opened by sync() and in use by this thread

bool desktopName(HDESK d, wchar_t (&name)[128]) {
    DWORD need = 0;
    name[0] = 0;
    return d && GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &need);
}
} // namespace

void enableFollow() { g_follow = true; }
bool following() { return g_follow.load(); }

bool sync() {
    if (!g_follow.load()) return false;
    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) return false; // in transition; the caller tries again soon
    wchar_t now[128], mine[128];
    if (!desktopName(input, now) ||
        (desktopName(GetThreadDesktop(GetCurrentThreadId()), mine) && wcscmp(now, mine) == 0)) {
        CloseDesktop(input);
        return false;
    }
    if (!SetThreadDesktop(input)) {
        const DWORD e = GetLastError();
        CloseDesktop(input);
        static std::atomic<uint64_t> lastLog{0};
        const uint64_t t = GetTickCount64();
        if (t - lastLog.exchange(t) > 5000)
            appendLogFile(L"Não foi possível acompanhar a área de trabalho \"" + std::wstring(now) + L"\" (erro " + std::to_wstring(e) + L").");
        return false;
    }
    if (t_desk) CloseDesktop(t_desk);
    t_desk = input;
    return true;
}

bool inputOnUserDesktop() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t name[128];
    const bool ok = desktopName(input, name) && _wcsicmp(name, L"Default") == 0;
    CloseDesktop(input);
    return ok;
}

UserScope::UserScope() {
    if (!g_follow.load()) { ok_ = true; return; }
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return;
    if (!WTSQueryUserToken(session, &token_)) { token_ = nullptr; return; } // nobody logged on
    ok_ = ImpersonateLoggedOnUser(token_) != FALSE;
}

UserScope::~UserScope() {
    if (ok_ && token_ && !RevertToSelf()) TerminateProcess(GetCurrentProcess(), 1); // never go on with the wrong identity
    if (token_) CloseHandle(token_);
}

} // namespace desktop
