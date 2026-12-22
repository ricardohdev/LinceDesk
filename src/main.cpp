#include "net.h"
#include "launcher.h"
#include "viewer.h"
#include "ui_theme.h"
#include "common.h"
#include "service.h"
#include <commctrl.h>
#include <memory>

// Windows 11 throttles minimized/occluded processes: EcoQoS lowers CPU speed and timeBeginPeriod(1) is ignored,
// which collapses capture/frame pacing when the LinceDesk window is minimized. Opt out of both.
static void disablePowerThrottling() {
    struct ThrottlingState { ULONG Version; ULONG ControlMask; ULONG StateMask; };
    const ULONG kExecutionSpeed = 0x1, kIgnoreTimerResolution = 0x4;
    const int kProcessPowerThrottling = 4; // PROCESS_INFORMATION_CLASS::ProcessPowerThrottling
    typedef BOOL (WINAPI *SetProcessInformationFn)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<SetProcessInformationFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
    if (!fn) return;
    ThrottlingState st{ 1, kExecutionSpeed | kIgnoreTimerResolution, 0 };
    if (!fn(GetCurrentProcess(), kProcessPowerThrottling, &st, sizeof(st))) {
        st.ControlMask = kExecutionSpeed; // older Windows 10 builds reject the timer flag
        fn(GetCurrentProcess(), kProcessPowerThrottling, &st, sizeof(st));
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    disablePowerThrottling();
    theme::enableDpiAwareness();
    net::init();

    int exitCode = 0;
    if (service::runCommandLine(exitCode)) {
        net::cleanup();
        return exitCode;
    }

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);

    Gdiplus::GdiplusStartupInput gsi;
    ULONG_PTR gdipToken = 0;
    Gdiplus::GdiplusStartup(&gdipToken, &gsi, nullptr);

    LauncherWindow::registerClass(hInst);
    ViewerWindow::registerClass(hInst);

    auto launcher = std::make_unique<LauncherWindow>(hInst);
    if (!launcher->create()) {
        MessageBoxW(nullptr, L"Não foi possível iniciar o LinceDesk.", L"LinceDesk", MB_OK | MB_ICONERROR);
        Gdiplus::GdiplusShutdown(gdipToken);
        net::cleanup();
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        HWND lh = launcher ? launcher->hwnd() : nullptr;
        if (lh && msg.hwnd && (msg.hwnd == lh || IsChild(lh, msg.hwnd))) {
            if (IsDialogMessageW(lh, &msg)) continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    launcher.reset();
    Gdiplus::GdiplusShutdown(gdipToken);
    net::cleanup();
    return 0;
}
