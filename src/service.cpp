#include "net.h"
#include "service.h"
#include "server.h"
#include "desktop.h"
#include "crypto.h"
#include "ui_theme.h"
#include <winsvc.h>
#include <wtsapi32.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace service {
namespace {

constexpr const wchar_t* kName = L"LinceDesk";
constexpr const wchar_t* kDisplayName = L"LinceDesk - acesso remoto";
constexpr const wchar_t* kDescription =
    L"Permite acessar este computador pelo LinceDesk também na tela de login e nos avisos de administrador do Windows.";
constexpr const wchar_t* kPipePrefix = L"\\\\.\\pipe\\LinceDesk-";
constexpr DWORD kMaxSettings = 4096;

// Exit codes of the elevated installer.
enum InstallResult : int {
    IR_OK = 0,
    IR_SETTINGS = 20,
    IR_FILES = 21,
    IR_MANAGER = 22,
    IR_START = 23,
    IR_STOP = 24,
    IR_REBOOT = 25,
};

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v == INVALID_HANDLE_VALUE ? nullptr : v) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE v = nullptr) { if (h) CloseHandle(h); h = v; }
    explicit operator bool() const { return h != nullptr; }
};

struct ScHandle {
    SC_HANDLE h = nullptr;
    explicit ScHandle(SC_HANDLE v) : h(v) {}
    ~ScHandle() { if (h) CloseServiceHandle(h); }
    ScHandle(const ScHandle&) = delete;
    ScHandle& operator=(const ScHandle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

std::wstring installDir() {
    wchar_t* p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p)) && p) dir = std::wstring(p) + L"\\LinceDesk";
    if (p) CoTaskMemFree(p);
    return dir;
}

std::wstring dataDir() { return installDir() + L"\\data"; }

std::wstring systemTool(const wchar_t* name) {
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    return std::wstring(sys) + L"\\" + name;
}

DWORD serviceStatus(SC_HANDLE svc) {
    SERVICE_STATUS_PROCESS st{};
    DWORD need = 0;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&st), sizeof(st), &need)) return 0;
    return st.dwCurrentState;
}

bool waitStatus(SC_HANDLE svc, DWORD wanted, DWORD ms) {
    const uint64_t end = GetTickCount64() + ms;
    for (;;) {
        const DWORD s = serviceStatus(svc);
        if (s == wanted) return true;
        if (wanted == SERVICE_RUNNING && s == SERVICE_STOPPED) return false;
        if (GetTickCount64() >= end) return false;
        Sleep(100);
    }
}

bool stopService(SC_HANDLE svc) {
    if (serviceStatus(svc) == SERVICE_STOPPED) return true;
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    return waitStatus(svc, SERVICE_STOPPED, 25000);
}

// ------------------------------- Service process -------------------------------

SERVICE_STATUS_HANDLE g_status = nullptr;
HANDLE g_stop = nullptr;          // manual reset
HANDLE g_sessionChanged = nullptr; // auto reset

void report(DWORD state, DWORD error = NO_ERROR, DWORD hintMs = 0) {
    SERVICE_STATUS s{};
    s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s.dwCurrentState = state;
    s.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    s.dwWin32ExitCode = error;
    s.dwWaitHint = hintMs;
    SetServiceStatus(g_status, &s);
}

DWORD WINAPI controlHandler(DWORD control, DWORD, LPVOID, LPVOID) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report(SERVICE_STOP_PENDING, NO_ERROR, 20000);
            SetEvent(g_stop);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            SetEvent(g_sessionChanged);
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

struct Agent {
    Handle process;
    Handle stop;
    DWORD session = 0xFFFFFFFF;
    uint64_t startedMs = 0;
};

// Starts the agent as SYSTEM inside the given session. Only the stop event is inherited.
bool launchAgent(DWORD session, HANDLE job, Agent& a) {
    auto fail = [](const wchar_t* what) {
        const DWORD e = GetLastError();
        appendLogFile(std::wstring(L"Serviço: falha ao abrir o agente (") + what + L", erro " + std::to_wstring(e) + L").");
        return false;
    };
    Handle self, token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self.h)) return fail(L"token");
    if (!DuplicateTokenEx(self.h, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &token.h)) return fail(L"cópia do token");
    if (!SetTokenInformation(token.h, TokenSessionId, &session, sizeof(session))) return fail(L"sessão");

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    a.stop.reset(CreateEventW(&sa, TRUE, FALSE, nullptr));
    if (!a.stop) return fail(L"evento");

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<uint8_t> buf(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) return fail(L"atributos");
    HANDLE inherit[] = { a.stop.h };
    wchar_t desktopName[] = L"winsta0\\default";
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.lpDesktop = desktopName;
    si.lpAttributeList = attrs;
    std::wstring cmd = L"\"" + getExePath() + L"\" --agent " + std::to_wstring(reinterpret_cast<uintptr_t>(a.stop.h));
    PROCESS_INFORMATION pi{};
    BOOL ok = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr) &&
              CreateProcessAsUserW(token.h, getExePath().c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr,
                                   installDir().c_str(), &si.StartupInfo, &pi);
    const DWORD e = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!ok) { SetLastError(e); return fail(L"processo"); }
    if (!AssignProcessToJobObject(job, pi.hProcess)) { // without the job it could outlive the service
        const DWORD je = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        SetLastError(je);
        return fail(L"job");
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    a.process.reset(pi.hProcess);
    a.session = session;
    a.startedMs = GetTickCount64();
    return true;
}

void stopAgent(Agent& a) {
    if (!a.process) return;
    SetEvent(a.stop.h);
    if (WaitForSingleObject(a.process.h, 12000) != WAIT_OBJECT_0) {
        TerminateProcess(a.process.h, 1);
        WaitForSingleObject(a.process.h, 2000);
    }
    a.process.reset();
    a.stop.reset();
    a.session = 0xFFFFFFFF;
}

void supervise() {
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &li, sizeof(li));

    Agent agent;
    DWORD backoffMs = 1000;
    uint64_t retryAt = 0;
    while (WaitForSingleObject(g_stop, 0) != WAIT_OBJECT_0) {
        const DWORD session = WTSGetActiveConsoleSessionId();
        if (agent.process && WaitForSingleObject(agent.process.h, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(agent.process.h, &code);
            const bool quick = GetTickCount64() - agent.startedMs < 10000;
            backoffMs = quick ? std::min<DWORD>(backoffMs * 2, 15000) : 1000;
            retryAt = GetTickCount64() + backoffMs;
            appendLogFile(L"Serviço: o agente terminou (código " + std::to_wstring(code) + L"); abrindo de novo.");
            agent.process.reset();
            agent.stop.reset();
        }
        // 0xFFFFFFFF: Windows is between sessions (log off, user switch).
        if (agent.process && session != 0xFFFFFFFF && session != agent.session) {
            appendLogFile(L"Serviço: a tela passou para a sessão " + std::to_wstring(session) + L".");
            stopAgent(agent);
            retryAt = 0;
        }
        if (!agent.process && session != 0xFFFFFFFF && GetTickCount64() >= retryAt) {
            if (!launchAgent(session, job.h, agent)) {
                backoffMs = std::min<DWORD>(backoffMs * 2, 15000);
                retryAt = GetTickCount64() + backoffMs;
            }
        }
        HANDLE waits[] = { g_stop, g_sessionChanged, agent.process.h };
        WaitForMultipleObjects(agent.process ? 3 : 2, waits, FALSE, 1000);
    }
    stopAgent(agent);
}

void WINAPI serviceMain(DWORD, LPWSTR*) {
    g_status = RegisterServiceCtrlHandlerExW(kName, controlHandler, nullptr);
    if (!g_status) return;
    report(SERVICE_START_PENDING, NO_ERROR, 5000);
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_sessionChanged = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    setServiceDataDir(dataDir());
    if (!g_stop || !g_sessionChanged) { report(SERVICE_STOPPED, ERROR_NOT_ENOUGH_MEMORY); return; }
    report(SERVICE_RUNNING);
    appendLogFile(L"Serviço LinceDesk " + exeVersionString() + L" iniciado.");
    supervise();
    appendLogFile(L"Serviço LinceDesk parado.");
    report(SERVICE_STOPPED);
}

// ------------------------------- Agent -------------------------------

// Clipboard and the "someone is connected" notice; the Server does the rest.
class AgentWindow {
public:
    explicit AgentWindow(Server& s) : server_(s) {}
    ~AgentWindow() {
        showTray(false);
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool create() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = &AgentWindow::wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"LinceDeskAgent";
        RegisterClassW(&wc);
        taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
        hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) return false;
        ChangeWindowMessageFilterEx(hwnd_, taskbarCreated_, MSGFLT_ALLOW, nullptr); // Explorer runs with lower integrity
        AddClipboardFormatListener(hwnd_);
        return true;
    }
    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
        auto* self = reinterpret_cast<AgentWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        return self && self->handle(m, l) ? 0 : DefWindowProcW(h, m, w, l);
    }

    bool handle(UINT m, LPARAM l) {
        if (m == kMsgServerEvent) {
            std::unique_ptr<ServerEvent> ev(reinterpret_cast<ServerEvent*>(l));
            if (ev->type == ServerEventType::SessionStarted) { client_ = ev->text; showTray(true); }
            else if (ev->type == ServerEventType::SessionEnded) { client_.clear(); showTray(false); }
            else if (ev->type == ServerEventType::IncomingClipboard && !ev->text.empty() && desktop::inputOnUserDesktop()) {
                lastClipboard_ = ev->text;
                theme::setClipboardText(ev->text);
            }
            return true;
        }
        if (m == WM_CLIPBOARDUPDATE) {
            std::wstring text;
            if (server_.hasClient() && desktop::inputOnUserDesktop() && theme::getClipboardText(text) && text != lastClipboard_) {
                lastClipboard_ = text;
                server_.sendClipboardUtf8(utf8(text));
            }
            return true;
        }
        if (taskbarCreated_ && m == taskbarCreated_) { // someone logged on while a client was connected
            trayShown_ = false;
            if (!client_.empty()) showTray(true);
            return true;
        }
        return false;
    }

    void showTray(bool on) {
        NOTIFYICONDATAW n{};
        n.cbSize = sizeof(n);
        n.hWnd = hwnd_;
        n.uID = 1;
        if (!on) {
            if (trayShown_) Shell_NotifyIconW(NIM_DELETE, &n);
            trayShown_ = false;
            return;
        }
        n.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
        n.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
        const std::wstring text = client_ + L" está conectado a este computador.";
        lstrcpynW(n.szTip, (L"LinceDesk — " + text).c_str(), int(std::size(n.szTip)));
        lstrcpynW(n.szInfoTitle, L"Acesso remoto em andamento", int(std::size(n.szInfoTitle)));
        lstrcpynW(n.szInfo, text.c_str(), int(std::size(n.szInfo)));
        n.dwInfoFlags = NIIF_INFO;
        if (Shell_NotifyIconW(trayShown_ ? NIM_MODIFY : NIM_ADD, &n)) trayShown_ = true;
    }

    Server& server_;
    HWND hwnd_ = nullptr;
    UINT taskbarCreated_ = 0;
    bool trayShown_ = false;
    std::wstring client_, lastClipboard_;
};

// ------------------------------- Elevated installer -------------------------------

bool readSettings(const std::wstring& pipe, Config& cfg) {
    if (pipe.rfind(kPipePrefix, 0) != 0) return false;
    Handle h(CreateFileW(pipe.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    if (!h) return false;
    std::string text;
    char buf[1024];
    DWORD got = 0;
    while (text.size() <= kMaxSettings && text.find("\nend\n") == std::string::npos && ReadFile(h.h, buf, sizeof(buf), &got, nullptr) && got)
        text.append(buf, got);
    return cfg.fromServiceText(text);
}

DWORD runHidden(const std::wstring& exe, const std::wstring& args) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return DWORD(-1);
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD ec = DWORD(-1);
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ec;
}

std::wstring firewallName() { return std::wstring(L"name=") + theme::kServiceFirewallRule; }

// Settings and log: SYSTEM and administrators only. The folder is inside Program Files, so nobody else can create it first.
bool prepareDataDir() {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };
    CreateDirectoryW(installDir().c_str(), nullptr);
    bool ok = CreateDirectoryW(dataDir().c_str(), &sa) != FALSE;
    if (!ok && GetLastError() == ERROR_ALREADY_EXISTS) ok = SetFileSecurityW(dataDir().c_str(), DACL_SECURITY_INFORMATION, sd) != FALSE;
    LocalFree(sd);
    return ok;
}

bool copyProgram() {
    if (_wcsicmp(getExePath().c_str(), installedExe().c_str()) == 0) return true;
    for (int i = 0; i < 30; ++i) { // the old agent may take a moment to let go of the file
        if (CopyFileW(getExePath().c_str(), installedExe().c_str(), FALSE)) return true;
        Sleep(100);
    }
    return false;
}

int elevatedInstall(const std::wstring& pipe) {
    Config cfg;
    if (!readSettings(pipe, cfg)) return IR_SETTINGS;
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE));
    if (!scm || installDir().empty()) return IR_MANAGER;
    ScHandle svc(OpenServiceW(scm.h, kName, SERVICE_ALL_ACCESS));
    if (svc && !stopService(svc.h)) return IR_STOP;

    if (!prepareDataDir() || !copyProgram()) return IR_FILES;
    setServiceDataDir(dataDir());
    cfg.save();
    Config check;
    check.load();
    if (check.hostPassword != cfg.hostPassword) return IR_FILES;

    const std::wstring cmd = L"\"" + installedExe() + L"\" --service";
    if (svc) {
        if (!ChangeServiceConfigW(svc.h, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd.c_str(),
                                  nullptr, nullptr, nullptr, nullptr, nullptr, kDisplayName)) return IR_MANAGER;
    } else {
        svc.h = CreateServiceW(scm.h, kName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                               SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!svc) return IR_MANAGER;
    }
    SERVICE_DESCRIPTIONW desc{ const_cast<LPWSTR>(kDescription) };
    ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_DESCRIPTION, &desc);
    SC_ACTION actions[] = { { SC_ACTION_RESTART, 2000 }, { SC_ACTION_RESTART, 10000 }, { SC_ACTION_RESTART, 60000 } };
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 3600;
    fa.cActions = DWORD(std::size(actions));
    fa.lpsaActions = actions;
    ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    // Private networks by default; an existing rule keeps the scope chosen in "Liberar firewall".
    const std::wstring netsh = systemTool(L"netsh.exe");
    if (runHidden(netsh, L"advfirewall firewall show rule " + firewallName()) != 0) {
        runHidden(netsh, L"advfirewall firewall add rule " + firewallName() + L" dir=in action=allow protocol=TCP program=\"" +
                         installedExe() + L"\" profile=private,domain remoteip=LocalSubnet enable=yes");
    }
    if (!StartServiceW(svc.h, 0, nullptr) || !waitStatus(svc.h, SERVICE_RUNNING, 15000)) return IR_START;
    return IR_OK;
}

int elevatedRemove() {
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) return IR_MANAGER;
    ScHandle svc(OpenServiceW(scm.h, kName, SERVICE_ALL_ACCESS));
    if (svc) {
        if (!stopService(svc.h)) return IR_STOP;
        if (!DeleteService(svc.h)) return IR_MANAGER;
    } else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) {
        return IR_MANAGER;
    }
    runHidden(systemTool(L"netsh.exe"), L"advfirewall firewall delete rule " + firewallName());
    bool later = false;
    auto removeFile = [&](const std::wstring& f) {
        for (int i = 0; i < 30; ++i) {
            if (DeleteFileW(f.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return;
            Sleep(100);
        }
        MoveFileExW(f.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        later = true;
    };
    for (const wchar_t* f : { L"\\config.ini", L"\\lince.log", L"\\lince.old.log" }) removeFile(dataDir() + f);
    removeFile(installedExe());
    RemoveDirectoryW(dataDir().c_str());
    RemoveDirectoryW(installDir().c_str());
    return later ? IR_REBOOT : IR_OK;
}

std::wstring resultText(DWORD code) {
    switch (code) {
        case IR_SETTINGS: return L"Não foi possível passar as configurações ao serviço.";
        case IR_FILES: return L"Não foi possível gravar os arquivos do serviço em Arquivos de Programas.";
        case IR_MANAGER: return L"O Windows não aceitou o registro do serviço.";
        case IR_START: return L"O serviço foi instalado, mas não iniciou.";
        case IR_STOP: return L"O serviço não parou a tempo. Tente de novo.";
        default: return L"A operação falhou (código " + std::to_wstring(code) + L").";
    }
}

HANDLE runElevated(const std::wstring& exe, const std::wstring& params) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    return ShellExecuteExW(&sei) ? sei.hProcess : nullptr;
}

constexpr const wchar_t* kCancelled = L"Operação cancelada ou sem permissão de administrador.";

} // namespace

State state() {
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) return State::NotInstalled;
    ScHandle svc(OpenServiceW(scm.h, kName, SERVICE_QUERY_STATUS));
    if (!svc) return State::NotInstalled;
    const DWORD s = serviceStatus(svc.h);
    return s == SERVICE_RUNNING || s == SERVICE_START_PENDING ? State::Running : State::Stopped;
}

std::wstring installedExe() { return installDir() + L"\\LinceDesk.exe"; }

bool installedMatches(const std::wstring& exe) {
    std::ifstream a(std::filesystem::path(exe), std::ios::binary), b(std::filesystem::path(installedExe()), std::ios::binary);
    if (!a || !b) return false;
    using It = std::istreambuf_iterator<char>;
    return std::equal(It(a), It(), It(b), It());
}

bool install(const std::wstring& exe, const Config& cfg, std::wstring& message) {
    uint8_t rnd[16];
    crypto::randomBytes(rnd, sizeof(rnd));
    std::wstring pipe = kPipePrefix;
    for (uint8_t b : rnd) { wchar_t hex[3]; swprintf(hex, 3, L"%02x", b); pipe += hex; }

    // The password goes through this pipe: only this user, administrators and SYSTEM may open it, and only once.
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)", SDDL_REVISION_1, &sd, nullptr)) {
        message = resultText(IR_SETTINGS);
        return false;
    }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };
    Handle server(CreateNamedPipeW(pipe.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                   PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, kMaxSettings, 0, 0, &sa));
    LocalFree(sd);
    Handle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!server || !ready) { message = resultText(IR_SETTINGS); return false; }
    OVERLAPPED ov{};
    ov.hEvent = ready.h;
    if (!ConnectNamedPipe(server.h, &ov) && GetLastError() == ERROR_PIPE_CONNECTED) SetEvent(ready.h);

    auto cancelConnect = [&] { // ov lives on this stack: the kernel must be done with it before returning
        DWORD n = 0;
        if (CancelIoEx(server.h, &ov)) GetOverlappedResult(server.h, &ov, &n, TRUE);
    };

    Handle proc(runElevated(exe, L"--service-install " + pipe));
    if (!proc) {
        cancelConnect();
        message = kCancelled;
        return false;
    }
    HANDLE waits[] = { ready.h, proc.h };
    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 30000);
    std::string text = cfg.toServiceText();
    ULONG peer = 0;
    if (w == WAIT_OBJECT_0 && GetNamedPipeClientProcessId(server.h, &peer) && peer == GetProcessId(proc.h)) {
        OVERLAPPED wo{};
        Handle written(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        wo.hEvent = written.h;
        DWORD n = 0;
        if (WriteFile(server.h, text.data(), DWORD(text.size()), nullptr, &wo) || GetLastError() == ERROR_IO_PENDING)
            GetOverlappedResult(server.h, &wo, &n, TRUE); // fits the pipe buffer: does not wait for the reader
    } else {
        cancelConnect();
        DisconnectNamedPipe(server.h);
    }
    SecureZeroMemory(text.data(), text.size());
    DWORD code = DWORD(-1);
    if (WaitForSingleObject(proc.h, 90000) == WAIT_OBJECT_0) GetExitCodeProcess(proc.h, &code);
    if (code != IR_OK) { message = resultText(code); return false; }
    message = L"Serviço ativo: este PC aceita conexões também na tela de login e nos avisos de administrador.";
    return true;
}

bool remove(const std::wstring& exe, std::wstring& message) {
    Handle proc(runElevated(exe, L"--service-remove"));
    if (!proc) { message = kCancelled; return false; }
    DWORD code = DWORD(-1);
    if (WaitForSingleObject(proc.h, 90000) == WAIT_OBJECT_0) GetExitCodeProcess(proc.h, &code);
    if (code != IR_OK && code != IR_REBOOT) { message = resultText(code); return false; }
    message = code == IR_OK ? L"Serviço removido." : L"Serviço removido. Os arquivos restantes saem quando o PC reiniciar.";
    return true;
}

int runAgent(HANDLE stop) {
    Config cfg;
    cfg.load();
    Server server;
    AgentWindow window(server);
    if (!window.create()) return 2;
    ServerOptions opt;
    opt.port = uint16_t(cfg.port);
    opt.password = cfg.hostPassword;
    opt.requireApproval = cfg.requireApproval;
    opt.monitorConfig = cfg.monitor;
    opt.fps = cfg.fps;
    opt.clipboard = cfg.clipboardSync;
    opt.keepAwake = cfg.keepAwake;
    opt.gpuEncode = cfg.gpuEncode;
    opt.hevc = cfg.hevc;
    opt.sharp = cfg.sharp;
    opt.nativeResolution = cfg.nativeResolution;

    uint64_t retryAt = 0;
    for (;;) {
        if (!server.isRunning() && GetTickCount64() >= retryAt) { // the port may still belong to the previous agent
            std::wstring err;
            if (!server.start(opt, window.hwnd(), err)) retryAt = GetTickCount64() + 5000;
        }
        if (MsgWaitForMultipleObjects(1, &stop, FALSE, 1000, QS_ALLINPUT) == WAIT_OBJECT_0) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    server.stop();
    return 0;
}

bool runCommandLine(int& exitCode) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    const std::wstring verb = argc > 1 ? argv[1] : L"";
    const std::wstring arg = argc > 2 ? argv[2] : L"";
    LocalFree(argv);
    if (verb == L"--service") {
        SERVICE_TABLE_ENTRYW table[] = { { const_cast<LPWSTR>(kName), serviceMain }, { nullptr, nullptr } };
        exitCode = StartServiceCtrlDispatcherW(table) ? 0 : int(GetLastError());
    } else if (verb == L"--agent") {
        setServiceDataDir(dataDir());
        desktop::enableFollow();
        HANDLE stop = reinterpret_cast<HANDLE>(uintptr_t(_wcstoui64(arg.c_str(), nullptr, 10)));
        DWORD flags = 0;
        exitCode = stop && GetHandleInformation(stop, &flags) ? runAgent(stop) : 3;
    } else if (verb == L"--service-install") {
        exitCode = elevatedInstall(arg);
    } else if (verb == L"--service-remove") {
        exitCode = elevatedRemove();
    } else {
        return false;
    }
    return true;
}

} // namespace service
