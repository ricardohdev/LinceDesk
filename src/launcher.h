#pragma once
#include "client.h"
#include <shellapi.h>
#include "server.h"
#include "events.h"
#include "ui_theme.h"
#include "common.h"
#include "service.h"
#include <atomic>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class ViewerWindow;

class LauncherWindow {
public:
    explicit LauncherWindow(HINSTANCE hInst);
    ~LauncherWindow();

    static void registerClass(HINSTANCE hInst);
    bool create();
    HWND hwnd() const { return hwnd_; }
    void onMessageLoopIdle() {}
    void startAutoServer();

private:
    enum HitId {
        H_NONE = 0,
        H_NAV_HOST, H_NAV_CLIENT,
        H_HOST_START, H_HOST_DISCONNECT, H_HOST_SEND_FILE,
        H_HOST_COPY_PASS, H_HOST_REGEN_PASS, H_HOST_IP,
        H_HOST_TOGGLE_APPROVAL, H_HOST_TOGGLE_BLOCK, H_HOST_TOGGLE_CLIPBOARD, H_HOST_MONITOR, H_HOST_FPS, H_HOST_FIREWALL, H_HOST_ADMIN, H_HOST_RDP,
        H_CLIENT_CONNECT, H_CLIENT_RECENT, H_CLIENT_REMEMBER, H_CLIENT_SHOWPASS,
        H_COUNT
    };
    enum EditId {
        EDIT_HOST_PORT = 101, EDIT_HOST_PASS, EDIT_CLIENT_IP, EDIT_CLIENT_PORT, EDIT_CLIENT_PASS
    };
    struct LogItem { int level = 0; std::wstring time; std::wstring text; };
    struct ConnectResult;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // Layout & painting
    void layout();
    void setHit(int id, float x, float y, float w, float h);
    int hitAt(float lx, float ly) const;
    bool hitEnabled(int id) const;
    void paint(HDC hdc);
    void paintSidebar(Gdiplus::Graphics& g, float W, float H);
    void paintHeader(Gdiplus::Graphics& g, float W, bool hostPage);
    void paintHost(Gdiplus::Graphics& g, float W, float H);
    void paintClient(Gdiplus::Graphics& g, float W, float H);
    void drawCard(Gdiplus::Graphics& g, float x, float y, float w, float h, const wchar_t* title);
    void drawToggle(Gdiplus::Graphics& g, float x, float y, float w, float h, const std::wstring& title,
                    const std::wstring& subtitle, bool on, bool hover, bool enabled);
    void drawDropdown(Gdiplus::Graphics& g, float x, float y, float w, float h, const std::wstring& text,
                      bool hover, bool enabled);
    void drawCheckbox(Gdiplus::Graphics& g, float x, float y, bool checked, const std::wstring& label, bool hover);
    void drawPrimaryButton(Gdiplus::Graphics& g, float x, float y, float w, float h, const std::wstring& label,
                           bool hover, bool enabled, float fontSize = 13.5f);
    void drawButton(Gdiplus::Graphics& g, float x, float y, float w, float h, const std::wstring& label,
                    bool hover, bool enabled, int style, float fontSize = 12.5f);
    void drawFieldBg(Gdiplus::Graphics& g, float x, float y, float w, float h, bool focused, bool disabled);
    int drawWrapped(Gdiplus::Graphics& g, const std::wstring& text, float x, float y, float w, float lineH,
                    float px, const Gdiplus::Color& color, int maxLines = 10);

    // State helpers
    void addLog(int level, const std::wstring& text, bool persistFile = true);
    void refreshAddresses();
    void updateTray(bool add);
    void updateTrayTip();
    void updateEditFonts();
    void syncHostPortEdit();
    void setPage(int page);
    void applyHostBlocker();
    void failSafeUnblock();
    void hostCopyText(const std::wstring& text);
    void applyHostClipboard(const std::wstring& text);
    std::wstring editText(HWND h) const;
    int selectedMonitorConfig() const { return monitorConfig_; }
    void showRdpBannerInfo();
    void startHost();
    void stopHost();
    void regeneratePassword();
    void hostSendFile();
    void chooseHostMonitor();
    void chooseHostFps();
    void toggleApproval();
    void toggleBlockInput();
    void toggleClipboard();
    void toggleKeepAwake();
    void toggleGpuEncode();
    void toggleHevc();
    void toggleNativeResolution();
    void toggleSharp();
    void freeFirewall();
    // Windows service: while it runs, its agent is the server and this window only edits the settings.
    bool serviceOn() const { return service_ == service::State::Running; }
    void refreshService();
    bool applyService();
    void toggleService();
    void elevate();
    void doConnect();
    void connectRecent();
    void finishConnect(ConnectResult* res);
    void handleEditChange(int id);
    void handleEditEnter(int id);
    void setClientPasswordVisible(bool show);
    void requestExit();
    void hideToTray();
    void restoreFromTray();
    void showTrayMenu();
    void handleTray(WPARAM wParam, LPARAM lParam);
    void handleServerEvent(ServerEvent* ev);
    void handleConnectResult(ConnectResult* res);
    void drainConnectResults();

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    Config cfg_;
    Server server_;
    service::State service_ = service::State::NotInstalled;
    bool rdpWarning_ = false;
    float scale_ = 1.0f;
    int page_ = 0;
    int hover_ = 0;
    bool trackingMouse_ = false;
    bool quitting_ = false;
    bool creating_ = false;
    bool suppressEditEvents_ = false;

    HWND edits_[6] = {};
    HICON logo_ = nullptr; // program icon at the sidebar size
    int logoPx_ = 0;
    HFONT editFont_ = nullptr;
    HFONT passFont_ = nullptr;
    HBRUSH editBrush_ = nullptr;
    HBRUSH readonlyBrush_ = nullptr;

    std::vector<NetAddress> addrs_;
    std::vector<MonitorDesc> monitors_;
    int monitorConfig_ = -1;
    std::wstring hostError_;
    uint64_t hostErrorUntil_ = 0;
    std::deque<LogItem> logs_;

    RECT hit_[H_COUNT] = {};
    bool hitValid_[H_COUNT] = {};

    // Client page
    bool connecting_ = false;
    std::thread connectThread_;
    std::wstring clientError_;
    std::wstring connectHostText_;
    uint16_t connectPort_ = 0;
    std::string connectPassword_; // of the attempt in progress
    bool clientPassEdited_ = false; // typed since the last attempt
    std::atomic<bool> connectWaiting_{false}; // the host is still busy with a session, trying again
    std::atomic<bool> connectCancel_{false};
    bool showClientPassword_ = false;
    std::unique_ptr<ViewerWindow> viewer_;

    // Clipboard (host side)
    bool hostHasIgnoreClipboard_ = false;
    std::wstring hostIgnoreClipboardText_;
    std::wstring hostLastClipboardText_;

    // Host transfer status
    std::wstring hostTransferText_;

    // Tray
    NOTIFYICONDATAW tray_{};
    bool trayAdded_ = false;
    UINT taskbarCreatedMsg_ = 0;


    // Timers / polling
    int tickCount_ = 0;

    friend struct EditSubclassTag;
};
