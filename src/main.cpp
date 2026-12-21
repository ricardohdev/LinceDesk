#include "net.h"
#include "launcher.h"
#include "viewer.h"
#include "ui_theme.h"
#include "common.h"
#include <commctrl.h>
#include <memory>

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    theme::enableDpiAwareness();
    net::init();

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
