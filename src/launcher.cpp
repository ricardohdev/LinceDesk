#include "launcher.h"
#include "viewer.h"
#include "input.h"
#include "protocol.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <set>

using namespace Gdiplus;
using namespace theme;

namespace {
constexpr float kWinW = 1080.0f, kWinH = 700.0f, kSideW = 232.0f;
constexpr float kLeftX = 260.0f, kLeftW = 486.0f, kRightX = 764.0f, kRightW = 288.0f;
constexpr float kCardAY = 96.0f, kCardAH = 164.0f;
constexpr float kCardBY = 274.0f, kCardBH = 178.0f;
constexpr float kCardFY = 466.0f, kCardFH = 164.0f;
constexpr float kCardCY = 96.0f, kCardCH = 316.0f;
constexpr float kCardDY = 426.0f, kCardDH = 178.0f;
constexpr float kClientX = 366.0f, kClientW = 580.0f, kClientY = 108.0f, kClientH = 384.0f;
constexpr float kRecentY = 506.0f, kRecentH = 104.0f;

float computeScaleForWorkArea(const RECT& work, float dpiScale) {
    float sx = float(work.right - work.left - 24) / kWinW;
    float sy = float(work.bottom - work.top - 24) / kWinH;
    float s = std::min(dpiScale, std::min(sx, sy));
    return std::max(0.65f, s);
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

LRESULT CALLBACK editSubclassProc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (msg == WM_SETFOCUS) {
        LRESULT r = DefSubclassProc(h, msg, w, l);
        SendMessageW(h, EM_SETSEL, 0, -1);
        return r;
    }
    if (msg == WM_KEYDOWN && w == VK_RETURN) {
        PostMessageW(GetParent(h), kMsgEditEnter, WPARAM(GetDlgCtrlID(h)), 0);
        return 0;
    }
    if (msg == WM_CHAR && (w == VK_RETURN || w == VK_TAB)) return 0;
    return DefSubclassProc(h, msg, w, l);
}

} // namespace

// After a drop the host only notices the dead session, and accepts another one, when its 12 s receive timeout ends.
constexpr uint64_t kBusyRetryMs = 15000;

struct LauncherWindow::ConnectResult {
    std::shared_ptr<ClientSession> session;
    ClientSessionInfo info;
    std::wstring error;
};

LauncherWindow::LauncherWindow(HINSTANCE hInst) : hInst_(hInst) {
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");
}

LauncherWindow::~LauncherWindow() {
    if (logo_) DestroyIcon(logo_);
    // The update worker only uses its own local data and PostMessage(hwnd); safe to detach on exit.
    connectCancel_ = true;
    if (connectThread_.joinable()) connectThread_.join();
    drainConnectResults();
    if (viewer_) { viewer_.reset(); }
    cfg_.save();
    if (input::inputBlockerInstalled()) input::uninstallInputBlocker();
    server_.stop();
    if (trayAdded_) { Shell_NotifyIconW(NIM_DELETE, &tray_); trayAdded_ = false; }
    if (editFont_) DeleteObject(editFont_);
    if (passFont_) DeleteObject(passFont_);
    if (editBrush_) DeleteObject(editBrush_);
    if (readonlyBrush_) DeleteObject(readonlyBrush_);
}

void LauncherWindow::registerClass(HINSTANCE hInst) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &LauncherWindow::wndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(101));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"LinceDeskLauncher";
    RegisterClassExW(&wc);
    registered = true;
}

bool LauncherWindow::create() {
    creating_ = true;
    cfg_.load();
    rdpWarning_ = isRemoteSession() || !isConsoleSession();
    monitorConfig_ = cfg_.monitor;
    monitors_ = enumerateMonitors();
    if (monitors_.empty()) monitors_ = enumerateMonitors();
    if (monitorConfig_ >= int(monitors_.size())) monitorConfig_ = 0;
    refreshAddresses();
    service_ = service::state();

    HDC sdc = GetDC(nullptr);
    int sysDpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
    if (sdc) ReleaseDC(nullptr, sdc);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    scale_ = computeScaleForWorkArea(work, float(sysDpi) / 96.0f);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT wr{ 0, 0, int(kWinW * scale_), int(kWinH * scale_) };
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    int w = wr.right - wr.left, h = wr.bottom - wr.top;
    int x = work.left + ((work.right - work.left) - w) / 2;
    int y = work.top + ((work.bottom - work.top) - h) / 2;

    editBrush_ = CreateSolidBrush(rgb(kField));
    readonlyBrush_ = CreateSolidBrush(rgb(0x0B1320));
    updateEditFonts();

    hwnd_ = CreateWindowExW(0, L"LinceDeskLauncher", L"LinceDesk — Acesso remoto na sua rede", style,
                            x, y, w, h, nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;
    theme::applyTitleBar(hwnd_);

    auto makeEdit = [&](int id, DWORD extraStyle, HFONT font) -> HWND {
        HWND e = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
                                 0, 0, 10, 10, hwnd_, HMENU(intptr_t(id)), hInst_, nullptr);
        SendMessageW(e, WM_SETFONT, WPARAM(font), TRUE);
        SendMessageW(e, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
        SendMessageW(e, EM_SETLIMITTEXT, 64, 0);
        SetWindowSubclass(e, editSubclassProc, UINT_PTR(id), 0);
        edits_[id - EDIT_HOST_PORT] = e;
        return e;
    };
    makeEdit(EDIT_HOST_PORT, ES_NUMBER, editFont_);
    SendMessageW(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT], EM_SETLIMITTEXT, 5, 0);
    makeEdit(EDIT_HOST_PASS, ES_READONLY, passFont_);
    makeEdit(EDIT_CLIENT_IP, 0, editFont_);
    SendMessageW(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT], EM_SETLIMITTEXT, 255, 0);
    SendMessageW(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT], EM_SETCUEBANNER, TRUE, LPARAM(L"Ex.: 192.168.0.50"));
    makeEdit(EDIT_CLIENT_PORT, ES_NUMBER, editFont_);
    SendMessageW(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT], EM_SETLIMITTEXT, 5, 0);
    makeEdit(EDIT_CLIENT_PASS, ES_PASSWORD, editFont_);
    SendMessageW(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT], EM_SETLIMITTEXT, 255, 0);
    SendMessageW(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT], EM_SETCUEBANNER, TRUE, LPARAM(L"Senha exibida no outro computador"));

    suppressEditEvents_ = true;
    syncHostPortEdit();
    SetWindowTextW(edits_[EDIT_HOST_PASS - EDIT_HOST_PORT], wide(cfg_.hostPassword).c_str());
    SetWindowTextW(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT], wide(cfg_.lastHost).c_str());
    SetWindowTextW(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT], std::to_wstring(cfg_.lastPort).c_str());
    if (cfg_.rememberClientPassword) SetWindowTextW(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT], wide(cfg_.lastPassword).c_str());
    suppressEditEvents_ = false;

    page_ = 0;
    layout();
    updateTray(true);

    if (rdpWarning_) {
        addLog(2, L"ATENÇÃO: o LinceDesk foi iniciado dentro de uma sessão RDP/remota. Aplicativos com licenciamento vinculado à sessão local podem abrir em modo de avaliação. Feche esta sessão e abra o LinceDesk diretamente no computador licenciado.", true);
        addLog(2, L"Detalhe técnico: SM_REMOTESESSION ativo ou sessão atual diferente da sessão do console físico.", true);
    } else {
        addLog(0, L"LinceDesk iniciado na sessão física (console) deste computador.", true);
    }
    creating_ = false;

    ShowWindow(hwnd_, SW_SHOW);
    theme::applyTitleBar(hwnd_);
    UpdateWindow(hwnd_);
    if (serviceOn()) {
        addLog(1, L"O serviço do LinceDesk está ativo neste PC.", true);
        if (!service::installedMatches(getExePath()))
            addLog(2, L"O serviço usa outra versão do LinceDesk. Clique em Aplicar ao serviço para atualizar.", true);
    } else if (cfg_.autoStartServer) startAutoServer();
    return true;
}

void LauncherWindow::startAutoServer() {
    if (!server_.isRunning()) startHost();
}

void LauncherWindow::updateEditFonts() {
    if (editFont_) DeleteObject(editFont_);
    if (passFont_) DeleteObject(passFont_);
    editFont_ = CreateFontW(-int(15.0f * scale_ + 0.5f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, theme::monoFont());
    passFont_ = CreateFontW(-int(17.0f * scale_ + 0.5f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, theme::monoFont());
    for (HWND e : edits_) {
        if (e) SendMessageW(e, WM_SETFONT, WPARAM(e == edits_[EDIT_HOST_PASS - EDIT_HOST_PORT] ? passFont_ : editFont_), TRUE);
    }
}

void LauncherWindow::setHit(int id, float x, float y, float w, float h) {
    hit_[id] = { int(llround(x)), int(llround(y)), int(llround(x + w)), int(llround(y + h)) };
    hitValid_[id] = true;
}

void LauncherWindow::layout() {
    for (int i = 0; i < H_COUNT; ++i) hitValid_[i] = false;
    setHit(H_NAV_HOST, 18, 104, 196, 46);
    setHit(H_NAV_CLIENT, 18, 156, 196, 46);
    setHit(H_HOST_START, kLeftX + 18, kCardBY + 124, 156, 36);
    setHit(H_HOST_DISCONNECT, kLeftX + 184, kCardBY + 124, 150, 36);
    setHit(H_HOST_SEND_FILE, kLeftX + 344, kCardBY + 124, 124, 36);
    setHit(H_HOST_IP, kLeftX + 18, kCardAY + 28, 340, 58);
    setHit(H_HOST_COPY_PASS, kLeftX + 286, kCardAY + 112, 88, 36);
    setHit(H_HOST_REGEN_PASS, kLeftX + 382, kCardAY + 112, 86, 36);
    setHit(H_HOST_TOGGLE_APPROVAL, kRightX + 16, kCardCY + 32, kRightW - 32, 44);
    setHit(H_HOST_TOGGLE_BLOCK, kRightX + 16, kCardCY + 78, kRightW - 32, 46);
    setHit(H_HOST_TOGGLE_CLIPBOARD, kRightX + 16, kCardCY + 126, kRightW - 32, 44);
    setHit(H_HOST_MONITOR, kRightX + 16, kCardCY + 196, kRightW - 32, 34);
    setHit(H_HOST_FPS, kRightX + 16, kCardCY + 256, 112, 34);
    setHit(H_HOST_FIREWALL, kRightX + 138, kCardCY + 256, 134, 34);
    setHit(H_HOST_ADMIN, kRightX + kRightW - 124, 616, 124, 30);
    setHit(H_HOST_RDP, 696, 28, 356, 38);
    setHit(H_CLIENT_CONNECT, kClientX + 28, kClientY + 266, 524, 46);
    setHit(H_CLIENT_RECENT, kClientX, kRecentY, kClientW, kRecentH);
    setHit(H_CLIENT_REMEMBER, kClientX + 28, kClientY + 229, 330, 26);
    setHit(H_CLIENT_SHOWPASS, kClientX + kClientW - 28 - 84, kClientY + 156, 84, 20);

    auto physical = [&](float lx, float ly, float lw, float lh, int& x, int& y, int& w, int& h) {
        x = int(llround(lx * scale_)); y = int(llround(ly * scale_));
        w = int(llround(lw * scale_)); h = int(llround(lh * scale_));
    };
    auto placeEdit = [&](int editId, float fx, float fy, float fw, float fh, int page) {
        HWND e = edits_[editId - EDIT_HOST_PORT];
        if (!e) return;
        int x, y, w, h;
        physical(fx + 10, fy + 6, fw - 20, fh - 12, x, y, w, h);
        MoveWindow(e, x, y, w, h, TRUE);
        ShowWindow(e, page == page_ ? SW_SHOW : SW_HIDE);
    };
    placeEdit(EDIT_HOST_PORT, 654, 126, 74, 34, 0);
    placeEdit(EDIT_HOST_PASS, kLeftX + 18, kCardAY + 112, 260, 36, 0);
    placeEdit(EDIT_CLIENT_IP, kClientX + 28, kClientY + 102, 356, 42, 1);
    placeEdit(EDIT_CLIENT_PORT, kClientX + 396, kClientY + 102, 156, 42, 1);
    placeEdit(EDIT_CLIENT_PASS, kClientX + 28, kClientY + 178, 524, 42, 1);
}

void LauncherWindow::setPage(int page) {
    if (page_ == page) return;
    page_ = page;
    hover_ = 0;
    layout();
    if (page_ == 1) {
        SetFocus(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT]);
        SendMessageW(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT], EM_SETSEL, 0, -1);
    } else {
        SetFocus(hwnd_);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool LauncherWindow::hitEnabled(int id) const {
    bool hostHit = (id >= H_HOST_START && id <= H_HOST_RDP);
    bool clientHit = (id >= H_CLIENT_CONNECT && id <= H_CLIENT_SHOWPASS);
    if (hostHit && page_ != 0) return false;
    if (clientHit && page_ != 1) return false;
    switch (id) {
        case H_HOST_DISCONNECT:
        case H_HOST_SEND_FILE: return server_.isRunning() && server_.hasClient();
        case H_HOST_MONITOR: return !server_.isRunning();
        case H_HOST_ADMIN: return !isAdmin();
        case H_HOST_RDP: return rdpWarning_;
        case H_CLIENT_CONNECT: return !connecting_;
        case H_CLIENT_RECENT: return !connecting_ && !cfg_.recentHost.empty();
        default: return true;
    }
}

int LauncherWindow::hitAt(float lx, float ly) const {
    for (int id = 1; id < H_COUNT; ++id) {
        if (!hitValid_[id] || !hitEnabled(id)) continue;
        const RECT& r = hit_[id];
        if (lx >= r.left && lx < r.right && ly >= r.top && ly < r.bottom) return id;
    }
    return H_NONE;
}

void LauncherWindow::addLog(int level, const std::wstring& text, bool persistFile) {
    LogItem it;
    it.level = level;
    it.time = wide(nowTimeStringUtf8());
    it.text = text;
    logs_.push_front(it);
    if (logs_.size() > 120) logs_.pop_back();
    if (persistFile) appendLogFile(text);
    if (hwnd_) {
        RECT r{ int(kRightX * scale_), int(kCardDY * scale_), int((kRightX + kRightW) * scale_), int((kCardDY + kCardDH) * scale_) };
        InvalidateRect(hwnd_, &r, FALSE);
    }
}

void LauncherWindow::refreshAddresses() {
    auto a = getLocalIPv4Addresses();
    bool changed = a.size() != addrs_.size();
    if (!changed) {
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].ip != addrs_[i].ip || a[i].adapter != addrs_[i].adapter || a[i].preferred != addrs_[i].preferred) { changed = true; break; }
        }
    }
    if (changed) {
        addrs_ = std::move(a);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LauncherWindow::updateTray(bool add) {
    if (add) {
        ZeroMemory(&tray_, sizeof(tray_));
        tray_.cbSize = sizeof(tray_);
        tray_.hWnd = hwnd_;
        tray_.uID = 1;
        tray_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        tray_.uCallbackMessage = kMsgTray;
        tray_.hIcon = LoadIconW(hInst_, MAKEINTRESOURCEW(101));
        if (!tray_.hIcon) tray_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(tray_.szTip, L"LinceDesk", 128);
        trayAdded_ = Shell_NotifyIconW(NIM_ADD, &tray_) != FALSE;
        if (trayAdded_) updateTrayTip();
    } else if (trayAdded_) {
        Shell_NotifyIconW(NIM_DELETE, &tray_);
        trayAdded_ = false;
    }
}

void LauncherWindow::updateTrayTip() {
    if (!trayAdded_ || !hwnd_) return;
    wchar_t tip[128];
    if (server_.isRunning()) {
        if (server_.hasClient()) swprintf(tip, 128, L"LinceDesk — cliente conectado (%ls)", server_.clientName().c_str());
        else swprintf(tip, 128, L"LinceDesk — servidor ativo (porta %d)", cfg_.port);
    } else {
        swprintf(tip, 128, serviceOn() ? L"LinceDesk — serviço ativo" : L"LinceDesk — servidor parado");
    }
    tray_.uFlags = NIF_TIP;
    lstrcpynW(tray_.szTip, tip, 128);
    Shell_NotifyIconW(NIM_MODIFY, &tray_);
}

// ------------------------------- Actions -------------------------------

std::wstring LauncherWindow::editText(HWND h) const {
    if (!h) return L"";
    int n = GetWindowTextLengthW(h);
    std::wstring s(n + 1, L'\0');
    GetWindowTextW(h, s.data(), n + 1);
    s.resize(n);
    return s;
}

void LauncherWindow::syncHostPortEdit() {
    if (!edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]) return;
    bool old = suppressEditEvents_;
    suppressEditEvents_ = true;
    SetWindowTextW(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT], std::to_wstring(cfg_.port).c_str());
    suppressEditEvents_ = old;
}

void LauncherWindow::hostCopyText(const std::wstring& text) {
    if (text.empty()) return;
    hostIgnoreClipboardText_ = text;
    hostHasIgnoreClipboard_ = true;
    hostLastClipboardText_ = text;
    setClipboardText(text);
}

void LauncherWindow::applyHostClipboard(const std::wstring& text) {
    if (text.empty()) return;
    hostIgnoreClipboardText_ = text;
    hostHasIgnoreClipboard_ = true;
    hostLastClipboardText_ = text;
    setClipboardText(text);
}

void LauncherWindow::applyHostBlocker() {
    bool want = cfg_.blockLocalInput && server_.isRunning() && server_.hasClient();
    if (want && !input::inputBlockerInstalled()) {
        if (input::installInputBlocker(hwnd_)) {
            addLog(1, L"Teclado e mouse locais bloqueados durante a sessão. Emergência: Ctrl+Alt+F12.", true);
        } else {
            addLog(3, L"Não foi possível bloquear o teclado e mouse locais.", true);
        }
    } else if (!want && input::inputBlockerInstalled()) {
        input::uninstallInputBlocker();
        if (server_.isRunning()) addLog(0, L"Bloqueio de teclado/mouse locais desativado.", true);
    }
}

void LauncherWindow::failSafeUnblock() {
    if (input::inputBlockerInstalled()) input::uninstallInputBlocker();
    cfg_.blockLocalInput = false;
    cfg_.save();
    addLog(2, L"Bloqueio de entrada local desativado pela tecla de emergência (Ctrl+Alt+F12).", true);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::refreshService() {
    const service::State s = service::state();
    if (s == service_) return;
    service_ = s;
    updateTrayTip();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// Installs the service or updates it with this program and these settings (UAC prompt).
bool LauncherWindow::applyService() {
    const int port = _wtoi(editText(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]).c_str());
    if (port < 1024 || port > 65535) {
        addLog(3, L"Porta inválida. Use um valor entre 1024 e 65535.", true);
        return false;
    }
    cfg_.port = port;
    cfg_.save();
    const bool wasRunning = server_.isRunning();
    if (wasRunning) stopHost(); // the service needs the port
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    std::wstring msg;
    const bool ok = service::install(getExePath(), cfg_, msg);
    addLog(ok ? 1 : 3, msg, true);
    refreshService();
    if (!ok && wasRunning && !serviceOn()) startHost();
    return ok;
}

void LauncherWindow::toggleService() {
    if (service_ == service::State::NotInstalled) {
        const int r = MessageBoxW(hwnd_,
            L"Ativar o serviço do LinceDesk neste PC?\n\n"
            L"Quem tiver a senha poderá ver e controlar este computador a qualquer momento em que ele estiver ligado, "
            L"inclusive na tela de login e nos avisos de administrador, mesmo sem ninguém usando o PC.\n\n"
            L"O serviço inicia junto com o Windows e pode ser desativado neste mesmo menu. "
            L"O Windows vai pedir permissão de administrador.",
            L"LinceDesk — serviço do Windows", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND);
        if (r == IDYES) applyService();
        return;
    }
    if (service_ == service::State::Stopped) { applyService(); return; }
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    std::wstring msg;
    const bool ok = service::remove(getExePath(), msg);
    addLog(ok ? 1 : 3, msg, true);
    refreshService();
    if (ok && cfg_.autoStartServer) startAutoServer();
}

void LauncherWindow::startHost() {
    if (serviceOn()) return; // the agent already owns the port
    std::wstring ps = editText(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]);
    int port = _wtoi(ps.c_str());
    if (port < 1024 || port > 65535) {
        hostError_ = L"Porta inválida. Use um valor entre 1024 e 65535.";
        hostErrorUntil_ = net::nowMs() + 8000;
        addLog(3, hostError_, true);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    cfg_.port = port;
    cfg_.save();
    ServerOptions opt;
    opt.port = uint16_t(port);
    opt.password = cfg_.hostPassword;
    opt.requireApproval = cfg_.requireApproval;
    opt.monitorConfig = monitorConfig_;
    opt.fps = cfg_.fps;
    opt.clipboard = cfg_.clipboardSync;
    opt.keepAwake = cfg_.keepAwake;
    opt.gpuEncode = cfg_.gpuEncode;
    opt.hevc = cfg_.hevc;
    opt.sharp = cfg_.sharp;
    opt.nativeResolution = cfg_.nativeResolution;
    std::wstring err;
    if (!server_.start(opt, hwnd_, err)) {
        hostError_ = err;
        hostErrorUntil_ = net::nowMs() + 8000;
        addLog(3, L"Falha ao iniciar o servidor: " + err, true);
    } else {
        hostError_.clear();
        if (edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]) EnableWindow(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT], FALSE);
    }
    applyHostBlocker();
    updateTrayTip();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::stopHost() {
    if (!server_.isRunning()) return;
    server_.stop();
    if (edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]) EnableWindow(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT], TRUE);
    applyHostBlocker();
    updateTrayTip();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::regeneratePassword() {
    const std::string old = cfg_.hostPassword;
    cfg_.hostPassword = generatePassword(12);
    if (serviceOn() && !applyService()) { // never show a password that the service does not accept
        cfg_.hostPassword = old;
        cfg_.save();
        addLog(2, L"A senha não mudou.", true);
        return;
    }
    server_.setPassword(cfg_.hostPassword);
    cfg_.save();
    suppressEditEvents_ = true;
    SetWindowTextW(edits_[EDIT_HOST_PASS - EDIT_HOST_PORT], wide(cfg_.hostPassword).c_str());
    suppressEditEvents_ = false;
    addLog(1, L"Nova senha gerada e aplicada. Conexões já abertas não são afetadas.", true);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::toggleApproval() {
    cfg_.requireApproval = !cfg_.requireApproval;
    server_.setRequireApproval(cfg_.requireApproval);
    cfg_.save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::toggleBlockInput() {
    cfg_.blockLocalInput = !cfg_.blockLocalInput;
    cfg_.save();
    applyHostBlocker();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::toggleClipboard() {
    cfg_.clipboardSync = !cfg_.clipboardSync;
    server_.setClipboardEnabled(cfg_.clipboardSync);
    if (viewer_) viewer_->setClipboardEnabled(cfg_.clipboardSync);
    cfg_.save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::toggleKeepAwake() {
    cfg_.keepAwake = !cfg_.keepAwake;
    server_.setKeepAwake(cfg_.keepAwake);
    cfg_.save();
    addLog(0, cfg_.keepAwake ? L"Este PC fica acordado enquanto o servidor estiver ativo."
                             : L"Este PC pode dormir quando não houver sessão; dormindo, ele não aceita conexões.", true);
}

void LauncherWindow::toggleGpuEncode() {
    cfg_.gpuEncode = !cfg_.gpuEncode;
    server_.setGpuEncode(cfg_.gpuEncode);
    cfg_.save();
    addLog(0, cfg_.gpuEncode ? L"Vídeo codificado pela placa de vídeo, se ela for compatível: menos processador, um pouco mais de atraso."
                             : L"Vídeo codificado pelo processador.", true);
}

void LauncherWindow::toggleHevc() {
    cfg_.hevc = !cfg_.hevc;
    server_.setHevc(cfg_.hevc);
    cfg_.save();
    addLog(0, cfg_.hevc ? L"Vídeo em H.265 quando as placas de vídeo dos dois PCs suportarem: menos rede em pan, zoom e vídeos. Senão, H.264."
                        : L"Vídeo em H.264.", true);
}

void LauncherWindow::toggleSharp() {
    cfg_.sharp = !cfg_.sharp;
    server_.setSharp(cfg_.sharp);
    cfg_.save();
    addLog(0, cfg_.sharp ? L"Nitidez para CAD: a imagem fica exata onde a tela está parada ou muda pouco."
                         : L"Nitidez para CAD desligada: a imagem usa só vídeo comprimido.", true);
}

void LauncherWindow::toggleNativeResolution() {
    cfg_.nativeResolution = !cfg_.nativeResolution;
    server_.setNativeResolution(cfg_.nativeResolution);
    cfg_.save();
    addLog(0, cfg_.nativeResolution ? L"Telas acima de 1920x1080 são transmitidas na resolução nativa: mais nitidez, mais rede e processador."
                                    : L"Telas acima de 1920x1080 são reduzidas para 1080p na transmissão.", true);
}

void LauncherWindow::hostSendFile() {
    if (!server_.hasClient()) return;
    std::wstring path;
    if (!pickFileDialog(hwnd_, path)) return;
    std::wstring err;
    if (!server_.queueOutgoingFile(path, err)) {
        addLog(3, L"Não foi possível enviar o arquivo: " + err, true);
        MessageBoxW(hwnd_, (L"Não foi possível enviar o arquivo.\n\n" + err).c_str(), L"LinceDesk", MB_OK | MB_ICONWARNING);
    } else {
        addLog(0, L"Oferta de arquivo enviada: " + path.substr(path.find_last_of(L"\\/") + 1), true);
    }
}

void LauncherWindow::chooseHostMonitor() {
    if (server_.isRunning()) return;
    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < monitors_.size(); ++i) {
        UINT flags = MF_STRING | (monitorConfig_ == int(i) ? MF_CHECKED : 0);
        AppendMenuW(menu, flags, UINT_PTR(i + 1), monitors_[i].label.c_str());
    }
    if (monitors_.size() > 1) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (monitorConfig_ == -1 ? MF_CHECKED : 0), 1000, L"Todos os monitores (tela virtual)");
    }
    POINT pt{ int((kRightX + 16) * scale_), int((kCardCY + 196 + 34) * scale_) };
    ClientToScreen(hwnd_, &pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (cmd >= 1 && cmd <= int(monitors_.size())) {
        monitorConfig_ = cmd - 1;
    } else if (cmd == 1000) {
        monitorConfig_ = -1;
    } else {
        return;
    }
    cfg_.monitor = monitorConfig_;
    cfg_.save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::chooseHostFps() {
    static const int fpsOptions[] = { 15, 24, 30, 60 };
    HMENU menu = CreatePopupMenu();
    for (int i = 0; i < 4; ++i) {
        UINT flags = MF_STRING | (cfg_.fps == fpsOptions[i] ? MF_CHECKED : 0);
        std::wstring label = std::to_wstring(fpsOptions[i]) + L" fps";
        AppendMenuW(menu, flags, UINT_PTR(i + 1), label.c_str());
    }
    POINT pt{ int((kRightX + 16) * scale_), int((kCardCY + 256 + 34) * scale_) };
    ClientToScreen(hwnd_, &pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (cmd >= 1 && cmd <= 4) {
        cfg_.fps = fpsOptions[cmd - 1];
        cfg_.save();
        addLog(0, L"Taxa de quadros ajustada para " + std::to_wstring(cfg_.fps) + L" fps (aplicada na próxima conexão).", true);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LauncherWindow::freeFirewall() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Só redes privadas (recomendado)");
    AppendMenuW(menu, MF_STRING, 2, L"Rede local, inclusive marcada como Pública");
    AppendMenuW(menu, MF_STRING, 3, L"Qualquer origem (VPN ou outra sub-rede)");
    POINT pt{ int((kRightX + 138) * scale_), int((kCardCY + 256 + 34) * scale_) };
    ClientToScreen(hwnd_, &pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (cmd < 1) return;
    const FirewallScope scope = cmd == 1 ? FirewallScope::PrivateLan : (cmd == 2 ? FirewallScope::AnyLan : FirewallScope::Anywhere);
    std::wstring msg;
    bool ok = ensureFirewallRule(uint16_t(cfg_.port), scope, msg, serviceOn() ? service::installedExe() : L"");
    addLog(ok ? 1 : 2, msg, true);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::elevate() {
    if (isAdmin()) return;
    cfg_.save();
    if (server_.isRunning()) stopHost();
    if (viewer_) viewer_.reset();
    if (restartAsAdmin()) {
        quitting_ = true;
        DestroyWindow(hwnd_);
    } else {
        addLog(2, L"Elevação cancelada ou não autorizada.", true);
    }
}

void LauncherWindow::showRdpBannerInfo() {
    std::wstring msg =
        L"O LinceDesk detectou que este processo está rodando dentro de uma sessão RDP/remota ou fora da sessão do console físico.\n\n"
        L"Alguns aplicativos com licença vinculada ao computador podem abrir em modo de avaliação (trial) quando executados em sessão RDP. Para evitar isso:\n\n"
        L"1. Desconecte a área de trabalho remota (mstsc) deste computador;\n"
        L"2. Vá até o computador licenciado e abra o LinceDesk diretamente nele (sessão física);\n"
        L"3. Acesse esse computador usando o LinceDesk a partir do outro PC.\n\n"
        L"No computador licenciado, a janela “Este computador” não deve exibir este aviso.";
    MessageBoxW(hwnd_, msg.c_str(), L"LinceDesk — aviso de sessão RDP", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

void LauncherWindow::doConnect() {
    if (connecting_) return;
    if (viewer_ && viewer_->hwnd()) {
        ShowWindow(viewer_->hwnd(), SW_SHOW);
        SetForegroundWindow(viewer_->hwnd());
        return;
    }
    std::wstring host = trimW(editText(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT]));
    std::wstring portStr = trimW(editText(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT]));
    std::wstring pass = trimW(editText(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT]));
    int port = _wtoi(portStr.c_str());
    if (host.empty()) { clientError_ = L"Informe o endereço IP ou nome do computador remoto."; InvalidateRect(hwnd_, nullptr, FALSE); return; }
    bool badChar = false;
    for (wchar_t c : host) if (c <= L' ' || c == L'/' || c == L'\\' || c == L'@') { badChar = true; break; }
    if (badChar) { clientError_ = L"Endereço inválido. Use apenas o IP ou nome, sem http:// ou barras."; InvalidateRect(hwnd_, nullptr, FALSE); return; }
    if (port < 1024 || port > 65535) { clientError_ = L"Porta inválida. Use um valor entre 1024 e 65535."; InvalidateRect(hwnd_, nullptr, FALSE); return; }
    if (pass.empty()) { clientError_ = L"Digite a senha exibida no computador remoto."; InvalidateRect(hwnd_, nullptr, FALSE); return; }

    clientError_.clear();
    connecting_ = true;
    connectHostText_ = host;
    connectPort_ = uint16_t(port);
    cfg_.lastHost = utf8(host);
    cfg_.lastPort = port;
    if (cfg_.rememberClientPassword) cfg_.lastPassword = utf8(pass);
    cfg_.save();
    if (connectThread_.joinable()) connectThread_.join();
    std::string hostU = utf8(host), passU = utf8(pass);
    connectPassword_ = passU;
    clientPassEdited_ = false;
    connectWaiting_ = false;
    HWND h = hwnd_;
    connectThread_ = std::thread([this, h, hostU, passU, port] { // joined before this window goes away
        auto* res = new ConnectResult();
        const uint64_t giveUp = net::nowMs() + kBusyRetryMs;
        for (;;) {
            auto session = std::make_shared<ClientSession>();
            res->error.clear();
            if (session->connectTo(hostU, uint16_t(port), passU, res->info, res->error, 6000)) {
                res->session = session;
                break;
            }
            if (!session->hostBusy() || !session->canRetry() || connectCancel_ || net::nowMs() >= giveUp) break;
            connectWaiting_ = true;
            for (int waited = 0; waited < 1000 && !connectCancel_; waited += 100) Sleep(100);
        }
        if (!PostMessageW(h, kMsgConnectResult, 0, reinterpret_cast<LPARAM>(res))) {
            if (res->session) res->session->close();
            delete res;
        }
    });
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// Fills the form with the last computer and connects; without any password for it, asks for one.
void LauncherWindow::connectRecent() {
    if (connecting_ || cfg_.recentHost.empty()) return;
    const std::string pass = cfg_.recentPasswordFor(
        utf8(trimW(editText(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT]))),
        _wtoi(editText(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT]).c_str()),
        utf8(trimW(editText(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT]))), clientPassEdited_);
    suppressEditEvents_ = true;
    SetWindowTextW(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT], wide(cfg_.recentHost).c_str());
    SetWindowTextW(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT], std::to_wstring(cfg_.recentPort).c_str());
    SetWindowTextW(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT], wide(pass).c_str());
    suppressEditEvents_ = false;
    clientError_.clear();
    if (!pass.empty()) { doConnect(); return; }
    clientError_ = L"Digite a senha de " + wide(cfg_.recentName) + L" e clique em Conectar.";
    if (!cfg_.rememberClientPassword) clientError_ += L" Marque “Lembrar senha” para não precisar digitar de novo.";
    SetFocus(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT]);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::finishConnect(ConnectResult* res) {
    if (connectThread_.joinable()) connectThread_.join();
    connecting_ = false;
    const std::string password = std::move(connectPassword_);
    connectPassword_.clear();
    if (res->session) {
        cfg_.setRecent(utf8(res->info.hostName), utf8(connectHostText_), connectPort_, password);
        cfg_.save();
        std::wstring address = connectHostText_ + L":" + std::to_wstring(connectPort_);
        HWND owner = hwnd_;
        viewer_.reset();
        viewer_ = std::make_unique<ViewerWindow>(hInst_, owner, res->session, res->info, address,
                                                [this](const std::wstring& t) { addLog(0, t, true); });
        viewer_->setClipboardEnabled(cfg_.clipboardSync);
        viewer_->setFps(cfg_.viewerFps, [this](int fps) { cfg_.viewerFps = fps; cfg_.save(); });
        if (!viewer_->create()) {
            viewer_.reset();
            clientError_ = L"Não foi possível abrir a janela de visualização remota.";
            addLog(3, clientError_, true);
        } else {
            clientError_.clear();
            std::wstring target = res->info.hostName.empty() ? address : (res->info.hostName + L" (" + address + L")");
            addLog(1, L"Conexão estabelecida com " + target + L".", true);
        }
    } else {
        clientError_ = res->error;
        addLog(2, L"Falha ao conectar a " + connectHostText_ + L": " + res->error, true);
    }
    updateTrayTip();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::handleConnectResult(ConnectResult* res) {
    finishConnect(res);
    delete res;
}

void LauncherWindow::drainConnectResults() {
    if (!hwnd_) return;
    MSG m;
    while (PeekMessageW(&m, hwnd_, kMsgConnectResult, kMsgConnectResult, PM_REMOVE)) {
        auto* res = reinterpret_cast<ConnectResult*>(m.lParam);
        if (res) {
            if (res->session) res->session->close();
            delete res;
        }
    }
}

void LauncherWindow::setClientPasswordVisible(bool show) {
    showClientPassword_ = show;
    HWND e = edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT];
    SendMessageW(e, EM_SETPASSWORDCHAR, show ? 0 : WCHAR('*'), 0);
    InvalidateRect(e, nullptr, TRUE);
    InvalidateRect(hwnd_, nullptr, FALSE);
    SetFocus(e);
}

void LauncherWindow::handleEditChange(int id) {
    if (suppressEditEvents_) return;
    if (id == EDIT_HOST_PORT) {
        if (server_.isRunning()) return;
        int p = _wtoi(editText(edits_[EDIT_HOST_PORT - EDIT_HOST_PORT]).c_str());
        if (p >= 1024 && p <= 65535) {
            cfg_.port = p;
            cfg_.save();
        }
    } else if (id >= EDIT_CLIENT_IP && id <= EDIT_CLIENT_PASS) {
        if (id == EDIT_CLIENT_PASS) clientPassEdited_ = true;
        if (!connecting_ && !clientError_.empty()) {
            clientError_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

void LauncherWindow::handleEditEnter(int id) {
    if (id >= EDIT_CLIENT_IP && id <= EDIT_CLIENT_PASS) doConnect();
    else if (id == EDIT_HOST_PORT && !server_.isRunning()) startHost();
}

// ------------------------------- Tray -------------------------------

void LauncherWindow::hideToTray() {
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_HIDE);
    if (trayAdded_) {
        NOTIFYICONDATAW nid = tray_;
        nid.uFlags = NIF_INFO | NIF_TIP;
        nid.dwInfoFlags = NIIF_INFO;
        lstrcpynW(nid.szInfoTitle, L"LinceDesk continua ativo", 64);
        wchar_t info[256];
        if (server_.isRunning()) swprintf(info, 256, L"Servidor ativo na porta %d. Clique duas vezes neste ícone para abrir.", cfg_.port);
        else swprintf(info, 256, L"Clique duas vezes neste ícone para abrir.");
        lstrcpynW(nid.szInfo, info, 256);
        lstrcpynW(nid.szTip, tray_.szTip, 128);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void LauncherWindow::restoreFromTray() {
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_SHOW);
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LauncherWindow::showTrayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Abrir LinceDesk");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    refreshService();
    if (serviceOn()) AppendMenuW(m, MF_STRING, 8, L"Aplicar opções ao serviço");
    else AppendMenuW(m, MF_STRING, 2, server_.isRunning() ? L"Parar servidor" : L"Iniciar servidor");
    AppendMenuW(m, MF_STRING | (serviceOn() ? MF_CHECKED : 0), 7, L"Acesso também na tela de login e avisos do Windows (serviço)");
    AppendMenuW(m, MF_STRING | (cfg_.keepAwake ? MF_CHECKED : 0), 4, L"Manter este PC acordado com o servidor ativo");
    AppendMenuW(m, MF_STRING | (cfg_.sharp ? MF_CHECKED : 0), 9, L"Nitidez para CAD (imagem exata quando a tela para)");
    AppendMenuW(m, MF_STRING | (cfg_.gpuEncode ? MF_CHECKED : 0), 5, L"Usar a placa de vídeo para transmitir (menos CPU)");
    AppendMenuW(m, MF_STRING | (cfg_.hevc ? MF_CHECKED : 0), 10, L"Vídeo H.265 (menos rede; exige placa de vídeo compatível nos dois PCs)");
    AppendMenuW(m, MF_STRING | (cfg_.nativeResolution ? MF_CHECKED : 0), 6, L"Transmitir na resolução nativa (telas acima de 1080p)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"Sair");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(m);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (cmd == 1) restoreFromTray();
    else if (cmd == 2) {
        if (server_.isRunning()) stopHost();
        else startHost();
    } else if (cmd == 3) requestExit();
    else if (cmd == 4) toggleKeepAwake();
    else if (cmd == 5) toggleGpuEncode();
    else if (cmd == 6) toggleNativeResolution();
    else if (cmd == 7) toggleService();
    else if (cmd == 8) applyService();
    else if (cmd == 9) toggleSharp();
    else if (cmd == 10) toggleHevc();
}

void LauncherWindow::handleTray(WPARAM, LPARAM lParam) {
    UINT ev = UINT(lParam) & 0xFFFF;
    if (ev == WM_LBUTTONDBLCLK) restoreFromTray();
    else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) showTrayMenu();
}

void LauncherWindow::requestExit() {
    if (quitting_) return;
    quitting_ = true;
    cfg_.save();
    if (viewer_) viewer_.reset();
    if (server_.isRunning()) stopHost();
    if (input::inputBlockerInstalled()) input::uninstallInputBlocker();
    if (hwnd_) DestroyWindow(hwnd_);
}


// ------------------------------- Server events -------------------------------

void LauncherWindow::handleServerEvent(ServerEvent* ev) {
    if (!ev) return;
    switch (ev->type) {
        case ServerEventType::Log:
            addLog(ev->level, ev->text, false);
            break;
        case ServerEventType::SessionStarted:
            applyHostBlocker();
            updateTrayTip();
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case ServerEventType::SessionEnded:
            hostTransferText_.clear();
            applyHostBlocker();
            updateTrayTip();
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case ServerEventType::IncomingClipboard:
            applyHostClipboard(ev->text);
            break;
        case ServerEventType::Transfer: {
            if (!ev->done) {
                int pct = ev->total > 0 ? int((ev->cur * 100) / ev->total) : 0;
                std::wstring nm = ellipsize(ev->text, 28);
                hostTransferText_ = (ev->direction == 1 ? L"Recebendo " : L"Enviando ") + nm + L"  " + std::to_wstring(pct) +
                                    L"%  (" + formatBytes(ev->cur) + L" / " + formatBytes(ev->total) + L")";
            } else {
                hostTransferText_.clear();
                if (ev->direction == 2) {
                    if (ev->failed) addLog(3, L"Falha ao enviar " + ev->text + L": " + ev->detail, true);
                    else addLog(1, L"Arquivo enviado: " + ev->text, true);
                }
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case ServerEventType::TargetChanged:
            addLog(0, L"Cliente alterou a tela monitorada para: " + ev->text, true);
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case ServerEventType::EmergencyUnblock:
            failSafeUnblock();
            break;
    }
    delete ev;
}

// ------------------------------- Painting helpers -------------------------------

void LauncherWindow::drawCard(Graphics& g, float x, float y, float w, float h, const wchar_t* title) {
    fillRound(g, RectF(x, y, w, h), 14.0f, col(kPanel));
    drawRound(g, RectF(x, y, w, h), 14.0f, col(kBorder), 1.0f);
    if (title) {
        drawText(g, title, RectF(x + 18, y + 14, w - 36, 16), 10.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    }
}

void LauncherWindow::drawPrimaryButton(Graphics& g, float x, float y, float w, float h, const std::wstring& label,
                                       bool hover, bool enabled, float fontSize) {
    RectF r(x, y, w, h);
    if (!enabled) {
        fillRound(g, r, 10.0f, col(0x122033));
        drawRound(g, r, 10.0f, col(0x1F3350), 1.0f);
        drawText(g, label, r, fontSize, col(0x5E7695), F_BOLD, 1, 1, false, L"Segoe UI Semibold");
        return;
    }
    fillRound(g, r, 10.0f, col(hover ? kPrimaryHi : kPrimary));
    drawText(g, label, r, fontSize, col(kOnPrimary), F_BOLD, 1, 1, false, L"Segoe UI Semibold");
}

void LauncherWindow::drawButton(Graphics& g, float x, float y, float w, float h, const std::wstring& label,
                                bool hover, bool enabled, int style, float fontSize) {
    RectF r(x, y, w, h);
    Color fill, border, text;
    if (!enabled) {
        fill = col(0x101A2C); border = col(0x1B2A42); text = col(0x4B5F7A);
    } else if (style == 1) {
        fill = col(hover ? 0x451D26 : 0x2C151B);
        border = col(hover ? 0xB33A4A : 0x5A2A34);
        text = col(0xFECACA);
    } else {
        fill = col(hover ? 0x1E2E4A : 0x15223A);
        border = col(hover ? 0x3A557F : 0x263A5B);
        text = col(hover ? 0xFFFFFF : 0xDCE7F5);
    }
    fillRound(g, r, 9.0f, fill);
    drawRound(g, r, 9.0f, border, 1.0f);
    drawText(g, label, r, fontSize, text, F_BOLD, 1, 1, true, L"Segoe UI Semibold");
}

void LauncherWindow::drawFieldBg(Graphics& g, float x, float y, float w, float h, bool focused, bool disabled) {
    RectF r(x, y, w, h);
    fillRound(g, r, 9.0f, col(disabled ? 0x0B1320 : kField));
    drawRound(g, r, 9.0f, col(disabled ? 0x172338 : (focused ? kPrimary : kBorder)), focused ? 1.5f : 1.0f);
}

void LauncherWindow::drawToggle(Graphics& g, float x, float y, float w, float h, const std::wstring& title,
                                const std::wstring& subtitle, bool on, bool hover, bool enabled) {
    if (hover && enabled) fillRound(g, RectF(x - 8, y - 2, w + 16, h + 2), 9.0f, col(0xFFFFFF, 9));
    float textW = w - 54.0f;
    Color titleCol = col(enabled ? kText : kTextMute);
    Color subCol = col(enabled ? (hover ? kTextDim : 0x8FA3BE) : 0x4B5F7A);
    drawText(g, title, RectF(x, y + 3, textW, 18), 12.5f, titleCol, F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    drawText(g, subtitle, RectF(x, y + 22, textW, 16), 10.5f, subCol, F_REG, 0, 0, true);
    float sw = 40.0f, sh = 22.0f;
    float sx = x + w - sw, sy = y + (h - sh) / 2.0f;
    RectF sr(sx, sy, sw, sh);
    if (on) {
        if (enabled) fillRound(g, sr, sh / 2.0f, col(hover ? 0x5EEAD4 : kAccent));
        else fillRound(g, sr, sh / 2.0f, col(0x1C4A55));
        fillCircle(g, sx + sw - 11.0f, sy + sh / 2.0f, 8.0f, col(enabled ? kBgDeep : 0x7C93A8));
    } else {
        fillRound(g, sr, sh / 2.0f, col(0x0B1424));
        drawRound(g, sr, sh / 2.0f, col(enabled ? (hover ? 0x4A6288 : 0x314563) : 0x22314A), 1.2f);
        fillCircle(g, sx + 11.0f, sy + sh / 2.0f, 7.5f, col(enabled ? (hover ? 0xDCE7F5 : 0x9FB0C8) : 0x53657E));
    }
}

void LauncherWindow::drawDropdown(Graphics& g, float x, float y, float w, float h, const std::wstring& text,
                                  bool hover, bool enabled) {
    RectF r(x, y, w, h);
    fillRound(g, r, 9.0f, col(enabled ? kField : 0x0B1320));
    drawRound(g, r, 9.0f, col(enabled ? (hover ? 0x3D5B87 : kBorder) : 0x172338), 1.0f);
    drawText(g, text, RectF(x + 12, y, w - 36, h), 12.0f, col(enabled ? kText : 0x5E7695), F_REG, 0, 1, true);
    float cx = x + w - 17.0f, cy = y + h / 2.0f;
    Pen p(col(enabled ? (hover ? 0xE2F2FF : kTextDim) : 0x4B5F7A), 1.6f);
    p.SetLineJoin(LineJoinRound);
    g.DrawLine(&p, cx - 4.5f, cy - 2.0f, cx, cy + 2.5f);
    g.DrawLine(&p, cx, cy + 2.5f, cx + 4.5f, cy - 2.0f);
}

void LauncherWindow::drawCheckbox(Graphics& g, float x, float y, bool checked, const std::wstring& label, bool hover) {
    RectF box(x, y, 18, 18);
    if (checked) {
        fillRound(g, box, 5.0f, col(hover ? kPrimaryHi : kPrimary));
    } else {
        fillRound(g, box, 5.0f, col(kField));
        drawRound(g, box, 5.0f, col(hover ? 0x4C6B99 : 0x31476A), 1.2f);
    }
    if (checked) {
        Pen p(col(kOnPrimary), 2.1f);
        p.SetStartCap(LineCapRound);
        p.SetEndCap(LineCapRound);
        p.SetLineJoin(LineJoinRound);
        g.DrawLine(&p, x + 4.2f, y + 9.2f, x + 7.6f, y + 12.6f);
        g.DrawLine(&p, x + 7.6f, y + 12.6f, x + 13.8f, y + 5.4f);
    }
    drawText(g, label, RectF(x + 28, y - 2.5f, 300, 22), 12.0f, col(hover ? kText : 0xD3DFEE), F_REG, 0, 0, true);
}

int LauncherWindow::drawWrapped(Graphics& g, const std::wstring& text, float x, float y, float w, float lineH,
                                float px, const Color& color, int maxLines) {
    // Split into words, measure with the same font settings.
    Font font(L"Segoe UI", px, F_REG, UnitPixel);
    StringFormat sf;
    sf.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    std::vector<std::wstring> words;
    std::wstring cur;
    for (wchar_t c : text) {
        if (c == L' ') { if (!cur.empty()) { words.push_back(cur); cur.clear(); } }
        else cur += c;
    }
    if (!cur.empty()) words.push_back(cur);
    std::wstring line;
    int lines = 0;
    auto emit = [&](const std::wstring& s) {
        drawText(g, s, RectF(x, y + float(lines) * lineH, w, lineH + 3), px, color, F_REG, 0, 0, false);
        ++lines;
    };
    for (auto& word : words) {
        std::wstring candidate = line.empty() ? word : (line + L" " + word);
        RectF bounds;
        g.MeasureString(candidate.c_str(), -1, &font, RectF(0, 0, 10000, 1000), &sf, &bounds);
        if (bounds.Width > w && !line.empty()) {
            emit(line);
            if (lines >= maxLines) return lines;
            line = word;
        } else {
            line = candidate;
        }
    }
    if (!line.empty() && lines < maxLines) emit(line);
    return lines;
}

void LauncherWindow::paintSidebar(Graphics& g, float, float H) {
    SolidBrush bg(col(kSidebar));
    g.FillRectangle(&bg, 0.0f, 0.0f, kSideW, H);
    Pen edge(col(kBorder), 1.0f);
    g.DrawLine(&edge, kSideW - 0.5f, 0.0f, kSideW - 0.5f, H);

    // Logo mark
    const int logoPx = int(std::lround(42.0f * scale_));
    if (!logo_ || logoPx_ != logoPx) {
        if (logo_) DestroyIcon(logo_);
        logo_ = nullptr;
        logoPx_ = logoPx;
        if (FAILED(LoadIconWithScaleDown(hInst_, MAKEINTRESOURCEW(101), logoPx, logoPx, &logo_))) logo_ = nullptr;
    }
    if (logo_) {
        // Faint mint light behind the logo, the only decorative glow in the program.
        GraphicsPath glow;
        glow.AddEllipse(RectF(1.0f, 5.0f, 84.0f, 84.0f));
        PathGradientBrush light(&glow);
        light.SetCenterColor(col(kAccent, 46));
        const Color edgeColor = col(kAccent, 0);
        int count = 1;
        light.SetSurroundColors(&edgeColor, &count);
        g.FillPath(&light, &glow);
        g.Flush();
        HDC dc = g.GetHDC();
        DrawIconEx(dc, int(std::lround(22.0f * scale_)), int(std::lround(26.0f * scale_)), logo_, logoPx, logoPx, 0, nullptr, DI_NORMAL);
        g.ReleaseHDC(dc);
    }
    drawText(g, L"LinceDesk", RectF(74, 23, 150, 26), 19.0f, col(kText), F_BOLD, 0, 0, false, L"Segoe UI");
    drawText(g, L"ACESSO REMOTO LAN", RectF(74, 49, 150, 14), 9.0f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");

    auto drawIcon = [&](int type, float cx, float cy, const Color& c) {
        Pen p(c, 1.7f);
        p.SetLineJoin(LineJoinRound);
        if (type == 0) {
            drawRound(g, RectF(cx - 8.5f, cy - 6.5f, 17, 11.5f), 2.5f, c, 1.7f);
            g.DrawLine(&p, cx - 3.5f, cy + 8.5f, cx + 3.5f, cy + 8.5f);
            g.DrawLine(&p, cx, cy + 5.0f, cx, cy + 8.5f);
        } else {
            drawRound(g, RectF(cx - 9.0f, cy - 7.0f, 18, 14), 3.0f, c, 1.7f);
            g.DrawLine(&p, cx - 4.5f, cy, cx + 4.0f, cy);
            g.DrawLine(&p, cx + 0.6f, cy - 3.6f, cx + 4.2f, cy);
            g.DrawLine(&p, cx + 0.6f, cy + 3.6f, cx + 4.2f, cy);
        }
    };
    struct Nav { int id; float y; const wchar_t* label; int icon; };
    Nav items[2] = { { H_NAV_HOST, 104, L"Este computador", 0 }, { H_NAV_CLIENT, 156, L"Acessar computador", 1 } };
    for (auto& n : items) {
        bool active = (n.id == H_NAV_HOST && page_ == 0) || (n.id == H_NAV_CLIENT && page_ == 1);
        bool hover = hover_ == n.id;
        RectF r(18, n.y, 196, 46);
        if (active) {
            fillRound(g, r, 11.0f, col(kPrimaryBg));
            drawRound(g, r, 11.0f, col(0x24508A), 1.0f);
            fillRound(g, RectF(20, n.y + 12, 3, 22), 1.5f, col(kPrimary));
        } else if (hover) {
            fillRound(g, r, 11.0f, col(0xFFFFFF, 10));
        }
        Color ic = active ? col(kPrimaryText) : col(hover ? 0xDCE7F5 : 0x7E93AF);
        Color tc = active ? col(0xFFFFFF) : col(hover ? 0xE2ECF8 : 0xA9BAD1);
        drawIcon(n.icon, 48.0f, n.y + 23.0f, ic);
        drawText(g, n.label, RectF(66, n.y, 140, 46), 13.0f, tc, F_BOLD, 0, 1, true, L"Segoe UI Semibold");
    }

    // Server status line
    bool running = server_.isRunning();
    bool connected = server_.hasClient();
    float sy = 228.0f;
    fillCircle(g, 30.0f, sy, 3.5f, col(running ? (connected ? kPrimary : kSuccess) : (serviceOn() ? kSuccess : 0x4B5F7A)));
    std::wstring st = !running ? (serviceOn() ? L"Serviço ativo" : L"Servidor parado") : (connected ? (L"Cliente conectado") : (L"Servidor ativo  •  porta " + std::to_wstring(cfg_.port)));
    drawText(g, st, RectF(40, sy - 9, 174, 18), 11.0f, col(running ? kTextDim : kTextMute), F_REG, 0, 0, true);

    // Update button (official GitHub releases)

    // Bottom security card
    float by = H - 118.0f;
    fillRound(g, RectF(18, by, 196, 92), 13.0f, col(kBgDeep));
    drawRound(g, RectF(18, by, 196, 92), 13.0f, col(kBorder), 1.0f);
    drawGlyph(g, 0xE72E, RectF(30, by + 12, 18, 18), 12.5f, col(kAccent), 1, 1);
    drawText(g, L"Criptografia ativa", RectF(51, by + 12, 150, 18), 12.0f, col(0xE2F2FF), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    drawText(g, L"AES-256-GCM + PBKDF2", RectF(30, by + 38, 174, 15), 10.5f, col(0x8FA3BE), F_REG, 0, 0, true);
    drawText(g, L"Senha protegida (DPAPI)", RectF(30, by + 54, 174, 15), 10.5f, col(0x8FA3BE), F_REG, 0, 0, true);
    drawText(g, L"Nada sai da sua rede", RectF(30, by + 70, 174, 15), 10.5f, col(kAccentText), F_REG, 0, 0, true);
    drawText(g, L"LinceDesk " + exeVersionString() + L"  •  rede local", RectF(24, H - 21, 186, 14), 9.5f, col(kTextMute), F_REG, 0, 0, true);
}

void LauncherWindow::paintHost(Graphics& g, float, float H) {
    // Header
    drawText(g, L"Este computador", RectF(kLeftX, 21, 420, 32), 25.0f, col(kText), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    drawText(g, L"Acesso remoto rápido para a sua rede local. Sem nuvem e sem conta.", RectF(kLeftX, 55, 424, 18), 12.0f, col(kTextDim), F_REG, 0, 0, true);
    if (rdpWarning_) {
        bool hov = hover_ == H_HOST_RDP;
        RectF br(696, 28, 356, 38);
        fillRound(g, br, 10.0f, col(hov ? 0x4A3510 : 0x36270B));
        drawRound(g, br, 10.0f, col(hov ? 0xC58A20 : 0x8A5C16), 1.0f);
        drawGlyph(g, 0xE7BA, RectF(706, 28, 22, 38), 14.0f, col(kWarn), 1, 1);
        drawText(g, L"Sessão RDP detectada — licenças locais podem falhar", RectF(730, 28, 312, 38), 11.5f, col(0xFDE68A), F_BOLD, 0, 1, true, L"Segoe UI Semibold");
    }

    // ---------------- Card A: endereço ----------------
    drawCard(g, kLeftX, kCardAY, kLeftW, kCardAH, L"ENDEREÇO PARA CONEXÃO");
    drawText(g, L"PORTA", RectF(654, 110, 74, 14), 9.5f, col(kTextMute), F_BOLD, 2, 0, false, L"Segoe UI Semibold");
    bool portFocused = GetFocus() == edits_[EDIT_HOST_PORT - EDIT_HOST_PORT];
    drawFieldBg(g, 654, 126, 74, 34, portFocused, server_.isRunning());

    bool ipHover = hover_ == H_HOST_IP && !addrs_.empty();
    if (!addrs_.empty()) {
        drawText(g, wide(addrs_[0].ip), RectF(kLeftX + 18, kCardAY + 30, 330, 36), 25.0f, col(ipHover ? kPrimaryText : kText), F_BOLD, 0, 0, true, monoFont());
        std::wstring sub = addrs_[0].adapter + (ipHover ? L"  •  clique para copiar" : L"  •  endereço para conexão");
        if (addrs_.size() > 1) {
            sub += L"  •  +" + std::to_wstring(addrs_.size() - 1) + L" endereço(s)";
        }
        drawText(g, sub, RectF(kLeftX + 18, kCardAY + 67, 348, 18), 11.0f, col(ipHover ? kPrimaryText : kTextDim), F_REG, 0, 0, true);
    } else {
        drawText(g, L"Sem rede local", RectF(kLeftX + 18, kCardAY + 32, 330, 30), 19.0f, col(kWarn), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
        drawText(g, L"Conecte este PC a uma rede Wi-Fi ou cabo.", RectF(kLeftX + 18, kCardAY + 67, 348, 18), 11.0f, col(kTextDim), F_REG, 0, 0, true);
    }
    drawText(g, L"SENHA DE ACESSO", RectF(kLeftX + 18, kCardAY + 94, 200, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    bool passFocused = GetFocus() == edits_[EDIT_HOST_PASS - EDIT_HOST_PORT];
    drawFieldBg(g, kLeftX + 18, kCardAY + 112, 260, 36, passFocused, false);
    drawButton(g, kLeftX + 286, kCardAY + 112, 88, 36, L"Copiar", hover_ == H_HOST_COPY_PASS, true, 0, 12.0f);
    drawButton(g, kLeftX + 382, kCardAY + 112, 86, 36, L"Gerar nova", hover_ == H_HOST_REGEN_PASS, true, 0, 11.5f);

    // ---------------- Card B: sessão ----------------
    drawCard(g, kLeftX, kCardBY, kLeftW, kCardBH, L"SERVIDOR E SESSÃO");
    bool running = server_.isRunning();
    bool connected = server_.hasClient();
    uint64_t now = net::nowMs();
    uint32_t dotColor = 0x4B5F7A;
    std::wstring statusText, detailText, thirdText;
    int detailLevel = 0;
    if (serviceOn()) {
        statusText = L"Serviço do Windows ativo";
        dotColor = kSuccess;
        detailText = L"Este PC aceita conexões também na tela de login e nos avisos.";
        thirdText = L"Mudou a porta ou alguma opção? Aplique ao serviço.";
    } else if (!running) {
        statusText = L"Servidor parado";
        if (!hostError_.empty() && now < hostErrorUntil_) { detailText = hostError_; detailLevel = 3; }
        else detailText = L"Inicie o servidor para permitir conexões de outros computadores.";
    } else if (!connected) {
        statusText = L"Servidor ativo — aguardando conexão";
        dotColor = kSuccess;
        std::wstring ip = addrs_.empty() ? L"este computador" : wide(addrs_[0].ip);
        detailText = L"Escuta em " + ip + L":" + std::to_wstring(cfg_.port) + L"  •  aguardando cliente…";
    } else {
        dotColor = kPrimary;
        std::wstring cname = server_.clientName();
        statusText = L"Cliente conectado: " + cname;
        int rtt = server_.latencyMs();
        uint64_t elapsed = (now - server_.sessionStartMs()) / 1000;
        detailText = server_.clientIp() + (rtt >= 0 ? (L"  •  latência " + std::to_wstring(rtt) + L" ms") : L"") +
                     L"  •  há " + formatDuration(elapsed);
        if (!hostTransferText_.empty()) { thirdText = hostTransferText_; detailLevel = 4; }
        else {
            int t = server_.currentTarget();
            std::wstring tl = server_.sessionTargetLabel(t);
            thirdText = tl.empty() ? L"" : (L"Tela: " + tl);
        }
    }
    fillCircle(g, kLeftX + 24, kCardBY + 51, 4.5f, col(dotColor));
    drawText(g, statusText, RectF(kLeftX + 38, kCardBY + 39, kLeftW - 60, 24), 15.0f, col(kText), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    Color dcol = detailLevel == 3 ? col(kError) : col(kTextDim);
    drawText(g, detailText, RectF(kLeftX + 18, kCardBY + 66, kLeftW - 36, 18), 11.5f, dcol, F_REG, 0, 0, true);
    if (!thirdText.empty()) {
        drawText(g, thirdText, RectF(kLeftX + 18, kCardBY + 88, kLeftW - 36, 18), 11.5f,
                 col(detailLevel == 4 ? kPrimaryText : kTextMute), detailLevel == 4 ? F_BOLD : F_REG, 0, 0, true);
    }
    if (serviceOn()) {
        drawPrimaryButton(g, kLeftX + 18, kCardBY + 124, 156, 36, L"Aplicar ao serviço", hover_ == H_HOST_START, true, 13.0f);
    } else if (!running) {
        drawPrimaryButton(g, kLeftX + 18, kCardBY + 124, 156, 36, L"Iniciar servidor", hover_ == H_HOST_START, true, 13.0f);
    } else {
        drawButton(g, kLeftX + 18, kCardBY + 124, 156, 36, L"Parar servidor", hover_ == H_HOST_START, true, 1, 12.5f);
    }
    if (running && connected) {
        drawButton(g, kLeftX + 184, kCardBY + 124, 150, 36, L"Encerrar sessão", hover_ == H_HOST_DISCONNECT, true, 1, 12.5f);
        drawButton(g, kLeftX + 344, kCardBY + 124, 124, 36, L"Enviar arquivo", hover_ == H_HOST_SEND_FILE, true, 0, 12.0f);
    } else if (running) {
        drawText(g, L"A senha pode ser copiada acima e enviada ao usuário remoto.", RectF(kLeftX + 188, kCardBY + 126, 280, 32), 11.0f, col(kTextMute), F_REG, 0, 1, true);
    }

    // ---------------- Card F: dica de licenças locais / sessão RDP ----------------
    drawCard(g, kLeftX, kCardFY, kLeftW, kCardFH, L"LICENÇAS LOCAIS E SESSÃO RDP");
    {
        const wchar_t* tips[3] = {
            L"Seu aplicativo roda neste PC, na sessão física. O LinceDesk apenas espelha a tela e envia mouse/teclado — não existe sessão RDP.",
            L"Deixe este PC desbloqueado e o LinceDesk aberto na bandeja, ou ative o serviço no menu da bandeja para acessar também a tela de login.",
            L"Se o aviso de sessão RDP aparecer no topo, feche o mstsc e abra o LinceDesk diretamente neste computador."
        };
        float ty = kCardFY + 38.0f;
        for (int i = 0; i < 3; ++i) {
            fillCircle(g, kLeftX + 24.0f, ty + 9.0f, 2.6f, col(i == 2 && rdpWarning_ ? kWarn : kPrimary));
            int lines = drawWrapped(g, tips[i], kLeftX + 34.0f, ty, kLeftW - 52.0f, 16.5f, 11.3f,
                                    col(i == 2 && rdpWarning_ ? 0xFDE68A : 0xA9BBD3), 3);
            ty += float(lines) * 16.5f + 5.0f;
        }
    }

    // ---------------- Card C: opções ----------------
    drawCard(g, kRightX, kCardCY, kRightW, kCardCH, L"OPÇÕES");
    drawToggle(g, kRightX + 16, kCardCY + 32, kRightW - 32, 44, L"Pedir confirmação para conectar",
               L"Aviso neste PC antes de liberar o acesso", cfg_.requireApproval,
               hover_ == H_HOST_TOGGLE_APPROVAL, true);
    drawToggle(g, kRightX + 16, kCardCY + 78, kRightW - 32, 46, L"Bloquear mouse e teclado locais",
               L"Emergência para liberar: Ctrl+Alt+F12", cfg_.blockLocalInput,
               hover_ == H_HOST_TOGGLE_BLOCK, true);
    drawToggle(g, kRightX + 16, kCardCY + 126, kRightW - 32, 44, L"Compartilhar texto copiado",
               L"Área de transferência entre os dois PCs", cfg_.clipboardSync,
               hover_ == H_HOST_TOGGLE_CLIPBOARD, true);
    drawText(g, L"TELA MONITORADA", RectF(kRightX + 16, kCardCY + 180, 160, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    std::wstring monText;
    if (monitorConfig_ == -1) monText = monitors_.size() > 1 ? L"Todos os monitores" : (monitors_.empty() ? L"Monitor 1" : monitors_[0].label);
    else if (monitorConfig_ >= 0 && monitorConfig_ < int(monitors_.size())) monText = monitors_[monitorConfig_].label;
    else monText = L"Monitor 1";
    drawDropdown(g, kRightX + 16, kCardCY + 196, kRightW - 32, 34, monText, hover_ == H_HOST_MONITOR, !running);
    drawText(g, L"TAXA DE QUADROS", RectF(kRightX + 16, kCardCY + 240, 110, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    drawDropdown(g, kRightX + 16, kCardCY + 256, 112, 34, std::to_wstring(cfg_.fps) + L" fps", hover_ == H_HOST_FPS, true);
    drawButton(g, kRightX + 138, kCardCY + 256, 134, 34, L"Liberar firewall", hover_ == H_HOST_FIREWALL, true, 0, 11.5f);

    // ---------------- Card D: atividade ----------------
    drawCard(g, kRightX, kCardDY, kRightW, kCardDH, L"ATIVIDADE");
    int shown = 0;
    for (auto& it : logs_) {
        if (shown >= 5) break;
        float ly = kCardDY + 39.0f + float(shown) * 24.0f;
        drawText(g, it.time, RectF(kRightX + 18, ly, 52, 18), 10.0f, col(kTextMute), F_REG, 0, 0, false);
        Color tc = col(kTextDim);
        if (it.level == 1) tc = col(kAccentText);
        else if (it.level == 2) tc = col(0xFDE68A);
        else if (it.level == 3) tc = col(0xFCA5A5);
        else if (it.level == 4) tc = col(kPrimaryText);
        drawText(g, it.text, RectF(kRightX + 72, ly, kRightW - 88, 18), 11.2f, tc, F_REG, 0, 0, true);
        ++shown;
    }
    if (logs_.empty()) drawText(g, L"Sem atividades ainda.", RectF(kRightX + 18, kCardDY + 44, kRightW - 36, 18), 11.2f, col(kTextMute));

    // Footer
    drawText(g, L"Criptografia AES-256-GCM", RectF(kRightX, 620, 160, 24), 10.5f, col(kTextMute), F_REG, 0, 1, true);
    if (isAdmin()) {
        drawText(g, L"Administrador ✓", RectF(kRightX + kRightW - 130, 620, 130, 24), 10.5f, col(kAccentText), F_REG, 2, 1, false);
    } else {
        drawButton(g, kRightX + kRightW - 124, 616, 124, 30, L"Administrador", hover_ == H_HOST_ADMIN, true, 0, 11.0f);
    }
    (void)H;
}

void LauncherWindow::paintClient(Graphics& g, float, float) {
    drawText(g, L"Acessar computador", RectF(kLeftX, 21, 560, 32), 25.0f, col(kText), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    drawText(g, L"Controle outro PC desta rede como se estivesse sentado na frente dele.", RectF(kLeftX, 55, 640, 18), 12.0f, col(kTextDim), F_REG, 0, 0, true);

    float x = kClientX, y = kClientY, w = kClientW, h = kClientH;
    drawCard(g, x, y, w, h, nullptr);
    drawText(g, L"Conectar a um computador", RectF(x + 28, y + 22, w - 56, 28), 19.0f, col(kText), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
    drawText(g, L"Digite o endereço e a senha exibidos no LinceDesk do outro PC.", RectF(x + 28, y + 53, w - 56, 18), 12.0f, col(kTextDim), F_REG, 0, 0, true);

    drawText(g, L"ENDEREÇO IP OU NOME DO COMPUTADOR", RectF(x + 28, y + 85, 360, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    drawText(g, L"PORTA", RectF(x + 396, y + 85, 156, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    bool ipF = GetFocus() == edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT];
    bool portF = GetFocus() == edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT];
    drawFieldBg(g, x + 28, y + 102, 356, 42, ipF, connecting_);
    drawFieldBg(g, x + 396, y + 102, 156, 42, portF, connecting_);

    drawText(g, L"SENHA DE ACESSO", RectF(x + 28, y + 161, 200, 14), 9.5f, col(kTextMute), F_BOLD, 0, 0, false, L"Segoe UI Semibold");
    bool showHover = hover_ == H_CLIENT_SHOWPASS;
    drawText(g, showClientPassword_ ? L"Ocultar" : L"Mostrar", RectF(x + w - 28 - 84, y + 158, 84, 18), 11.0f,
             col(showHover ? kText : kPrimaryText), F_BOLD, 2, 0, false, L"Segoe UI Semibold");
    bool passF = GetFocus() == edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT];
    drawFieldBg(g, x + 28, y + 178, 524, 42, passF, connecting_);

    drawCheckbox(g, x + 28, y + 232, cfg_.rememberClientPassword, L"Lembrar senha neste computador", hover_ == H_CLIENT_REMEMBER);
    drawPrimaryButton(g, x + 28, y + 266, 524, 46, connecting_ ? L"Conectando…" : L"Conectar", hover_ == H_CLIENT_CONNECT, !connecting_, 14.0f);

    if (connecting_) {
        drawText(g, connectWaiting_ ? L"O outro PC ainda está encerrando uma sessão. Tentando de novo…"
                                    : L"Estabelecendo conexão segura com " + connectHostText_ + L"…", RectF(x + 28, y + 327, 524, 22), 12.0f, col(kPrimaryText), F_REG, 0, 0, true);
    } else if (!clientError_.empty()) {
        Font font(L"Segoe UI", 12.0f, F_REG, UnitPixel);
        std::wstring er = clientError_;
        // Wrap up to 2 lines, prefixed by a warning glyph.
        drawGlyph(g, 0xE783, RectF(x + 28, y + 326, 18, 20), 13.0f, col(kError), 1, 1);
        drawWrapped(g, er, x + 50.0f, y + 327.0f, 502.0f, 17.0f, 12.0f, col(0xFCA5A5), 2);
        (void)font;
    } else {
        drawText(g, L"A senha é exibida na tela “Este computador” do PC remoto.", RectF(x + 28, y + 327, 524, 20), 11.5f, col(kTextMute), F_REG, 0, 0, true);
    }

    if (!cfg_.recentHost.empty()) {
        const bool hov = hover_ == H_CLIENT_RECENT;
        drawCard(g, x, kRecentY, w, kRecentH, L"ÚLTIMO COMPUTADOR ACESSADO");
        if (hov) drawRound(g, RectF(x, kRecentY, w, kRecentH), 14.0f, col(kPrimary), 1.5f);
        drawGlyph(g, 0xE7F4, RectF(x + 24, kRecentY + 44, 36, 36), 26.0f, col(kPrimaryText), 1, 1);
        drawText(g, wide(cfg_.recentName), RectF(x + 74, kRecentY + 38, 330, 26), 17.0f, col(kText), F_BOLD, 0, 0, true, L"Segoe UI Semibold");
        std::wstring sub = wide(cfg_.recentHost) + L":" + std::to_wstring(cfg_.recentPort);
        if (cfg_.recentPassword.empty()) sub += L"  •  pede a senha";
        drawText(g, sub, RectF(x + 74, kRecentY + 65, 330, 18), 11.5f, col(kTextDim), F_REG, 0, 0, true);
        drawButton(g, x + w - 28 - 124, kRecentY + 44, 124, 36, L"Reconectar", hov, !connecting_, 0, 12.5f);
        return;
    }

    // Tips card
    drawCard(g, x, 506, w, 130, L"COMO FUNCIONA");
    const wchar_t* tips[3] = {
        L"No PC remoto, abra o LinceDesk e copie o endereço e a senha mostrados em “Este computador”.",
        L"Digite-os aqui e conecte: a tela física do outro PC aparece nesta janela.",
        L"Use seu software normalmente. Ele continua rodando no PC remoto, fora de qualquer sessão RDP."
    };
    float ty = 506.0f + 38.0f;
    for (int i = 0; i < 3; ++i) {
        fillCircle(g, x + 25.0f, ty + 9.0f, 2.6f, col(kPrimary));
        int lines = drawWrapped(g, std::to_wstring(i + 1) + L". " + tips[i], x + 34.0f, ty, w - 54.0f, 17.0f, 11.3f, col(0xA9BBD3), 2);
        ty += float(lines) * 17.0f + (i < 2 ? 2.5f : 0.0f);
    }
}

void LauncherWindow::paint(HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int W = rc.right, H = rc.bottom;
    if (W <= 0 || H <= 0) return;
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
    HGDIOBJ old = SelectObject(memDC, bmp);
    {
        Graphics g(memDC);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.ScaleTransform(scale_, scale_);
        float lw = float(W) / scale_, lh = float(H) / scale_;
        SolidBrush bg(col(kBg));
        g.FillRectangle(&bg, 0.0f, 0.0f, lw, lh);
        paintSidebar(g, lw, lh);
        if (page_ == 0) paintHost(g, lw, lh);
        else paintClient(g, lw, lh);
        g.Flush();
    }
    BitBlt(hdc, 0, 0, W, H, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, old);
    DeleteObject(bmp);
    DeleteDC(memDC);
}

// ------------------------------- Window proc -------------------------------

LRESULT CALLBACK LauncherWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* self = static_cast<LauncherWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    auto* self = reinterpret_cast<LauncherWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->proc(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT LauncherWindow::proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMsg_ && msg == taskbarCreatedMsg_) {
        trayAdded_ = false;
        updateTray(true);
        return 0;
    }
    switch (msg) {
        case WM_CREATE: {
            hwnd_ = hwnd;
            AddClipboardFormatListener(hwnd);
            SetTimer(hwnd, 1, 250, nullptr);
            layout();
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
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HWND ctl = reinterpret_cast<HWND>(lParam);
            int id = ctl ? GetDlgCtrlID(ctl) : 0;
            if (id >= EDIT_HOST_PORT && id <= EDIT_CLIENT_PASS) {
                HDC dc = reinterpret_cast<HDC>(wParam);
                bool disabled = !IsWindowEnabled(ctl);
                SetBkMode(dc, OPAQUE);
                SetBkColor(dc, rgb(disabled ? 0x0B1320 : kField));
                SetTextColor(dc, rgb(disabled ? kTextMute : kText));
                return reinterpret_cast<LRESULT>(disabled ? readonlyBrush_ : editBrush_);
            }
            break;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (id >= EDIT_HOST_PORT && id <= EDIT_CLIENT_PASS) {
                if (code == EN_CHANGE) {
                    handleEditChange(id);
                } else if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (id == IDOK) {
                if (page_ == 1) doConnect();
                else if (page_ == 0 && !server_.isRunning()) startHost();
                return 0;
            }
            if (id == IDCANCEL) return 0;
            break;
        }
        case kMsgEditEnter:
            handleEditEnter(int(wParam));
            return 0;
        case kMsgServerEvent:
            handleServerEvent(reinterpret_cast<ServerEvent*>(lParam));
            return 0;
        case kMsgConnectResult:
            handleConnectResult(reinterpret_cast<ConnectResult*>(lParam));
            return 0;
        case kMsgViewerClosed:
            if (viewer_) viewer_.reset();
            if (hwnd_) {
                InvalidateRect(hwnd_, nullptr, FALSE);
                SetForegroundWindow(hwnd_);
            }
            return 0;
        case kMsgBlockerEmergency:
            failSafeUnblock();
            return 0;
        case kMsgTray:
            handleTray(wParam, lParam);
            return 0;
        case WM_DISPLAYCHANGE: // the server follows the change by itself; this refreshes the options card
            monitors_ = enumerateMonitors();
            monitorConfig_ = cfg_.monitor < int(monitors_.size()) ? cfg_.monitor : 0;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CLIPBOARDUPDATE: {
            if (quitting_) return 0;
            std::wstring text;
            if (!getClipboardText(text)) return 0;
            if (hostHasIgnoreClipboard_ && text == hostIgnoreClipboardText_) { hostHasIgnoreClipboard_ = false; return 0; }
            if (text == hostLastClipboardText_) return 0;
            hostLastClipboardText_ = text;
            hostHasIgnoreClipboard_ = false;
            if (server_.hasClient()) server_.sendClipboardUtf8(utf8(text));
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!trackingMouse_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                trackingMouse_ = true;
            }
            float lx = float(short(LOWORD(lParam))) / scale_;
            float ly = float(short(HIWORD(lParam))) / scale_;
            int id = hitAt(lx, ly);
            if (id != hover_) {
                hover_ = id;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            if (hover_ != 0) { hover_ = 0; InvalidateRect(hwnd_, nullptr, FALSE); }
            return 0;
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                int id = hitAt(float(pt.x) / scale_, float(pt.y) / scale_);
                SetCursor(LoadCursorW(nullptr, id ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            float lx = float(short(LOWORD(lParam))) / scale_;
            float ly = float(short(HIWORD(lParam))) / scale_;
            int id = hitAt(lx, ly);
            SetFocus(hwnd_);
            if (id == H_NONE) return 0;
            switch (id) {
                case H_NAV_HOST: setPage(0); break;
                case H_NAV_CLIENT: setPage(1); break;
                case H_HOST_START:
                    if (serviceOn()) applyService();
                    else if (server_.isRunning()) stopHost(); else startHost();
                    break;
                case H_HOST_DISCONNECT:
                    if (server_.hasClient()) server_.disconnectActive(L"Sessão encerrada pelo computador.");
                    break;
                case H_HOST_SEND_FILE: hostSendFile(); break;
                case H_HOST_COPY_PASS: hostCopyText(editText(edits_[EDIT_HOST_PASS - EDIT_HOST_PORT])); break;
                case H_HOST_REGEN_PASS: regeneratePassword(); break;
                case H_HOST_IP:
                    if (!addrs_.empty()) hostCopyText(wide(addrs_[0].ip));
                    break;
                case H_HOST_TOGGLE_APPROVAL: toggleApproval(); break;
                case H_HOST_TOGGLE_BLOCK: toggleBlockInput(); break;
                case H_HOST_TOGGLE_CLIPBOARD: toggleClipboard(); break;
                case H_HOST_MONITOR: chooseHostMonitor(); break;
                case H_HOST_FPS: chooseHostFps(); break;
                case H_HOST_FIREWALL: freeFirewall(); break;
                case H_HOST_ADMIN: elevate(); break;
                case H_HOST_RDP: showRdpBannerInfo(); break;
                case H_CLIENT_CONNECT: doConnect(); break;
                case H_CLIENT_RECENT: connectRecent(); break;
                case H_CLIENT_REMEMBER: {
                    cfg_.rememberClientPassword = !cfg_.rememberClientPassword;
                    if (cfg_.rememberClientPassword) {
                        cfg_.lastPassword = utf8(editText(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT]));
                        // Ticked after connecting: the last computer's card must work too.
                        cfg_.recentPassword = cfg_.recentPasswordFor(
                            utf8(trimW(editText(edits_[EDIT_CLIENT_IP - EDIT_HOST_PORT]))),
                            _wtoi(editText(edits_[EDIT_CLIENT_PORT - EDIT_HOST_PORT]).c_str()),
                            utf8(trimW(editText(edits_[EDIT_CLIENT_PASS - EDIT_HOST_PORT]))), clientPassEdited_);
                    }
                    else { cfg_.lastPassword.clear(); cfg_.recentPassword.clear(); }
                    cfg_.save();
                    break;
                }
                case H_CLIENT_SHOWPASS: setClientPasswordVisible(!showClientPassword_); break;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_TIMER: {
            if (wParam != 1) break;
            ++tickCount_;
            if (tickCount_ % 16 == 0) { refreshAddresses(); refreshService(); }
            if (connecting_ && connectWaiting_ && page_ == 1) InvalidateRect(hwnd_, nullptr, FALSE);
            if (page_ == 0 && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
                RECT r{ int(kLeftX * scale_) - 2, int(kCardBY * scale_) - 2, int((kLeftX + kLeftW) * scale_) + 2, int((kCardBY + kCardBH) * scale_) + 2 };
                InvalidateRect(hwnd_, &r, FALSE);
            }
            if (hostError_.empty() == false && net::nowMs() > hostErrorUntil_) {
                hostError_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            RECT* suggested = reinterpret_cast<RECT*>(lParam);
            float dpiScale = float(HIWORD(wParam)) / 96.0f;
            HMONITOR mon = MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            GetMonitorInfoW(mon, &mi);
            RECT work = mi.rcWork;
            scale_ = computeScaleForWorkArea(work, dpiScale);
            updateEditFonts();
            DWORD style = DWORD(GetWindowLongPtrW(hwnd, GWL_STYLE));
            RECT wr{ 0, 0, int(kWinW * scale_), int(kWinH * scale_) };
            AdjustWindowRectEx(&wr, style, FALSE, 0);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, wr.right - wr.left, wr.bottom - wr.top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CLOSE:
            if (server_.isRunning() || viewer_) hideToTray();
            else requestExit();
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) { cfg_.save(); if (server_.isRunning()) server_.stop(); }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, 1);
            RemoveClipboardFormatListener(hwnd);
            updateTray(false);
            PostQuitMessage(0);
            return 0;
        case WM_NCDESTROY:
            KillTimer(hwnd, 1);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
