#include <winsock2.h>
#include <ws2tcpip.h>
#include "common.h"
#include <shlobj.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <iphlpapi.h>
#include <wtsapi32.h>
#include <shellapi.h>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <cstdio>
#include <cwctype>

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::wstring getExePath() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    return std::wstring(buf, n);
}

std::wstring getExeDir() {
    std::wstring p = getExePath();
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

static std::wstring g_serviceDir;
void setServiceDataDir(const std::wstring& dir) { g_serviceDir = dir; }

std::wstring getAppDataDir() {
    if (!g_serviceDir.empty()) return g_serviceDir;
    wchar_t* p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p)) && p) {
        dir = std::wstring(p) + L"\\LinceDesk";
        CoTaskMemFree(p);
    } else {
        wchar_t buf[MAX_PATH];
        GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
        dir = std::wstring(buf) + L"\\LinceDesk";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring getReceivedDir(HANDLE userToken) {
    wchar_t* p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, userToken, &p)) && p) {
        dir = std::wstring(p) + L"\\LinceDesk";
        CoTaskMemFree(p);
    } else {
        wchar_t buf[MAX_PATH];
        GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
        dir = std::wstring(buf) + L"\\Downloads\\LinceDesk";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void appendLogFile(const std::wstring& line) {
    // The service agent logs with its own identity even while it acts for the user.
    struct SelfScope {
        HANDLE token = nullptr;
        SelfScope() {
            if (!OpenThreadToken(GetCurrentThread(), TOKEN_IMPERSONATE, TRUE, &token)) token = nullptr;
            else RevertToSelf();
        }
        ~SelfScope() {
            if (!token) return;
            if (!SetThreadToken(nullptr, token)) TerminateProcess(GetCurrentProcess(), 1);
            CloseHandle(token);
        }
    } self;
    std::wstring path = getAppDataDir() + L"\\lince.log";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow > 4u * 1024u * 1024u) {
        std::wstring old = getAppDataDir() + L"\\lince.old.log";
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    std::ofstream f(std::filesystem::path(path), std::ios::binary | std::ios::app);
    if (f) {
        SYSTEMTIME st; GetLocalTime(&st);
        char ts[64];
        snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d  ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        f << ts << utf8(line) << "\r\n";
    }
}

std::string nowTimeStringUtf8() {
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[32];
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    return ts;
}

std::string getComputerNameUtf8() {
    wchar_t buf[256]; DWORD n = 256;
    if (!GetComputerNameW(buf, &n)) return "PC";
    return utf8(std::wstring(buf, n));
}

std::string getUserNameUtf8() {
    wchar_t buf[256]; DWORD n = 256;
    if (!GetUserNameW(buf, &n)) return "";
    return utf8(std::wstring(buf, n ? n - 1 : 0));
}

std::string generatePassword(int len) {
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
    const size_t alphaLen = sizeof(alphabet) - 1;
    std::string out(len, ' ');
    uint8_t rnd[64];
    size_t got = 0;
    while (got < size_t(len)) {
        size_t need = size_t(len) - got;
        if (need > sizeof(rnd)) need = sizeof(rnd);
        if (BCryptGenRandom(nullptr, rnd, ULONG(need), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            for (size_t i = 0; i < need; ++i) rnd[i] = uint8_t(rand());
        }
        for (size_t i = 0; i < need; ++i) out[got++] = alphabet[rnd[i] % alphaLen];
    }
    return out;
}

std::wstring formatBytes(uint64_t b) {
    wchar_t buf[64];
    if (b < 1024) swprintf(buf, 64, L"%llu B", (unsigned long long)b);
    else if (b < 1024ull * 1024) swprintf(buf, 64, L"%.1f KB", double(b) / 1024.0);
    else if (b < 1024ull * 1024 * 1024) swprintf(buf, 64, L"%.1f MB", double(b) / (1024.0 * 1024.0));
    else swprintf(buf, 64, L"%.2f GB", double(b) / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

std::wstring formatDuration(uint64_t sec) {
    wchar_t buf[64];
    uint64_t h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;
    if (h > 0) swprintf(buf, 64, L"%llu:%02llu:%02llu", (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
    else swprintf(buf, 64, L"%02llu:%02llu", (unsigned long long)m, (unsigned long long)s);
    return buf;
}

std::wstring formatClock() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t buf[16];
    swprintf(buf, 16, L"%02d:%02d", st.wHour, st.wMinute);
    return buf;
}

std::wstring sanitizeFileName(const std::wstring& name) {
    std::wstring base = name;
    size_t pos = base.find_last_of(L"\\/");
    if (pos != std::wstring::npos) base = base.substr(pos + 1);
    std::wstring out;
    for (wchar_t c : base) {
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) out += L'_';
        else out += c;
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    if (out.empty()) out = L"arquivo";
    if (out.size() > 180) out = out.substr(0, 180);
    std::wstring upper = out;
    for (auto& c : upper) c = towupper(c);
    static const wchar_t* reserved[] = { L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4", L"COM5",
                                         L"COM6", L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4",
                                         L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9" };
    size_t dot = upper.find(L'.');
    std::wstring stem = dot == std::wstring::npos ? upper : upper.substr(0, dot);
    for (auto r : reserved) if (stem == r) out = L"_" + out;
    return out;
}

static const char* kDpapiEntropy = "LinceDesk.DPAPI.v1";

std::string protectSecret(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB in{ DWORD(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data())) };
    DATA_BLOB ent{ DWORD(strlen(kDpapiEntropy)), reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy)) };
    DATA_BLOB out{};
    const DWORD flags = CRYPTPROTECT_UI_FORBIDDEN | (g_serviceDir.empty() ? 0 : CRYPTPROTECT_LOCAL_MACHINE);
    if (!CryptProtectData(&in, L"LinceDesk", &ent, nullptr, nullptr, flags, &out)) return {};
    DWORD chars = 0;
    CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &chars);
    std::string b64(chars, '\0');
    CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b64.data(), &chars);
    while (!b64.empty() && b64.back() == '\0') b64.pop_back();
    LocalFree(out.pbData);
    return "dpapi:" + b64;
}

std::string unprotectSecret(const std::string& stored) {
    if (stored.empty()) return {};
    if (stored.rfind("dpapi:", 0) != 0) return {}; // refuse plaintext fallback
    std::string b64 = stored.substr(6);
    DWORD binLen = 0;
    if (!CryptStringToBinaryA(b64.c_str(), DWORD(b64.size()), CRYPT_STRING_BASE64, nullptr, &binLen, nullptr, nullptr)) return {};
    std::vector<BYTE> bin(binLen);
    if (!CryptStringToBinaryA(b64.c_str(), DWORD(b64.size()), CRYPT_STRING_BASE64, bin.data(), &binLen, nullptr, nullptr)) return {};
    DATA_BLOB in{ binLen, bin.data() };
    DATA_BLOB ent{ DWORD(strlen(kDpapiEntropy)), reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy)) };
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
}

static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

void Config::load() {
    hostPassword.clear();
    std::wstring path = getAppDataDir() + L"\\config.ini";
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    std::string line;
    std::string hostEnc, clientEnc, recentEnc;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        try {
            if (k == "port") port = std::stoi(v);
            else if (k == "fps") fps = std::stoi(v);
            else if (k == "viewerFps") viewerFps = std::stoi(v);
            else if (k == "monitor") monitor = std::stoi(v);
            else if (k == "requireApproval") requireApproval = (v == "1");
            else if (k == "blockLocalInput") blockLocalInput = (v == "1");
            else if (k == "autoStartServer") autoStartServer = (v == "1");
            else if (k == "rememberClientPassword") rememberClientPassword = (v == "1");
            else if (k == "clipboardSync") clipboardSync = (v == "1");
            else if (k == "keepAwake") keepAwake = (v == "1");
            else if (k == "gpuEncode") gpuEncode = (v == "1");
            else if (k == "hevc") hevc = (v == "1");
            else if (k == "sharp") sharp = (v == "1");
            else if (k == "nativeResolution") nativeResolution = (v == "1");
            else if (k == "lastHost") lastHost = v;
            else if (k == "lastPort") lastPort = std::stoi(v);
            else if (k == "recentName") recentName = v;
            else if (k == "recentHost") recentHost = v;
            else if (k == "recentPort") recentPort = std::stoi(v);
            else if (k == "recentPassEnc") recentEnc = v;
            else if (k == "hostPassEnc") hostEnc = v;
            else if (k == "clientPassEnc") clientEnc = v;
        } catch (...) {}
    }
    if (port < 1024 || port > 65535) port = 47890;
    if (lastPort < 1024 || lastPort > 65535) lastPort = 47890;
    if (fps != 10 && fps != 15 && fps != 24 && fps != 30 && fps != 60) fps = 30;
    if (viewerFps < 5 || viewerFps > 60) viewerFps = 0;
    hostPassword = unprotectSecret(hostEnc);
    if (hostPassword.size() < 6) hostPassword = generatePassword(12);
    if (recentPort < 1024 || recentPort > 65535) recentPort = 47890;
    if (rememberClientPassword) {
        lastPassword = unprotectSecret(clientEnc);
        recentPassword = unprotectSecret(recentEnc);
    }
}

void Config::setRecent(const std::string& name, const std::string& host, int port, const std::string& password) {
    // The name comes from the other computer: control characters would let it write other lines of the file.
    std::wstring clean;
    for (wchar_t c : wide(name)) if (c >= 32 && c != 127 && clean.size() < 64) clean += c;
    recentName = trim(utf8(clean));
    if (recentName.empty()) recentName = host;
    recentHost = host;
    recentPort = port;
    recentPassword = rememberClientPassword ? password : std::string();
}

std::string Config::recentPasswordFor(const std::string& formHost, int formPort, const std::string& formPassword, bool edited) const {
    const bool sameComputer = formHost.empty() || (formHost == recentHost && formPort == recentPort);
    if (sameComputer && !formPassword.empty() && (edited || recentPassword.empty())) return formPassword;
    return recentPassword;
}

void Config::save() const {
    std::wstring path = getAppDataDir() + L"\\config.ini";
    std::ofstream f(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << "port=" << port << "\r\n";
    f << "fps=" << fps << "\r\n";
    f << "viewerFps=" << viewerFps << "\r\n";
    f << "monitor=" << monitor << "\r\n";
    f << "requireApproval=" << (requireApproval ? 1 : 0) << "\r\n";
    f << "blockLocalInput=" << (blockLocalInput ? 1 : 0) << "\r\n";
    f << "autoStartServer=" << (autoStartServer ? 1 : 0) << "\r\n";
    f << "rememberClientPassword=" << (rememberClientPassword ? 1 : 0) << "\r\n";
    f << "clipboardSync=" << (clipboardSync ? 1 : 0) << "\r\n";
    f << "keepAwake=" << (keepAwake ? 1 : 0) << "\r\n";
    f << "sharp=" << (sharp ? 1 : 0) << "\r\n";
    f << "gpuEncode=" << (gpuEncode ? 1 : 0) << "\r\n";
    f << "hevc=" << (hevc ? 1 : 0) << "\r\n";
    f << "nativeResolution=" << (nativeResolution ? 1 : 0) << "\r\n";
    f << "lastHost=" << lastHost << "\r\n";
    f << "lastPort=" << lastPort << "\r\n";
    f << "recentName=" << recentName << "\r\n";
    f << "recentHost=" << recentHost << "\r\n";
    f << "recentPort=" << recentPort << "\r\n";
    f << "recentPassEnc=" << (rememberClientPassword ? protectSecret(recentPassword) : std::string()) << "\r\n";
    f << "hostPassEnc=" << protectSecret(hostPassword) << "\r\n";
    f << "clientPassEnc=" << (rememberClientPassword ? protectSecret(lastPassword) : std::string()) << "\r\n";
}

std::string Config::toServiceText() const {
    std::ostringstream o;
    o << "port=" << port << "\nfps=" << fps << "\nmonitor=" << monitor << "\nrequireApproval=" << requireApproval
      << "\nclipboardSync=" << clipboardSync << "\nkeepAwake=" << keepAwake << "\ngpuEncode=" << gpuEncode << "\nhevc=" << hevc << "\nsharp=" << sharp
      << "\nnativeResolution=" << nativeResolution << "\npassword=" << hostPassword << "\nend\n";
    return o.str();
}

bool Config::fromServiceText(const std::string& text) {
    std::istringstream in(text);
    std::string line;
    bool complete = false;
    while (std::getline(in, line)) {
        if (line == "end") { complete = true; break; }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return false;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "password") { hostPassword = v; continue; }
        int n = 0;
        try { n = std::stoi(v); } catch (...) { return false; }
        if (k == "port") port = n;
        else if (k == "fps") fps = n;
        else if (k == "monitor") monitor = n;
        else if (k == "requireApproval") requireApproval = n != 0;
        else if (k == "clipboardSync") clipboardSync = n != 0;
        else if (k == "keepAwake") keepAwake = n != 0;
        else if (k == "gpuEncode") gpuEncode = n != 0;
        else if (k == "hevc") hevc = n != 0;
        else if (k == "sharp") sharp = n != 0;
        else if (k == "nativeResolution") nativeResolution = n != 0;
    }
    return complete && port >= 1024 && port <= 65535 && hostPassword.size() >= 6;
}

std::vector<NetAddress> getLocalIPv4Addresses() {
    std::vector<NetAddress> result;
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf(size);
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return result;
    auto isVirtualName = [](const std::wstring& n) {
        std::wstring l = n;
        for (auto& c : l) c = towlower(c);
        static const wchar_t* keys[] = { L"virtual", L"vmware", L"virtualbox", L"vbox", L"hyper-v", L"vethernet", L"wsl",
                                         L"loopback", L"tailscale", L"zerotier", L"vpn", L"tap-windows", L"tunnel", L"bluetooth", L"npcap" };
        for (auto k : keys) if (l.find(k) != std::wstring::npos) return true;
        return false;
    };
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        bool hasGw = a->FirstGatewayAddress != nullptr;
        std::wstring friendly = a->FriendlyName ? a->FriendlyName : L"Rede";
        bool virt = isVirtualName(friendly);
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string s(ip);
            if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0) continue;
            bool dup = false;
            for (auto& e : result) if (e.ip == s) { dup = true; break; }
            if (dup) continue;
            NetAddress na;
            na.ip = s;
            na.adapter = friendly;
            na.preferred = hasGw && !virt;
            result.push_back(na);
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const NetAddress& a, const NetAddress& b) {
        return a.preferred && !b.preferred;
    });
    return result;
}

bool isRemoteSession() {
    return GetSystemMetrics(SM_REMOTESESSION) != 0;
}

bool isConsoleSession() {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    DWORD active = WTSGetActiveConsoleSessionId();
    if (active == 0xFFFFFFFF) return true;
    return sid == active;
}

bool isAdmin() {
    BOOL admin = FALSE;
    PSID grp = nullptr;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &grp)) {
        CheckTokenMembership(nullptr, grp, &admin);
        FreeSid(grp);
    }
    return admin != FALSE;
}

bool runElevatedAndWait(const std::wstring& file, const std::wstring& params, DWORD& exitCode) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = file.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    exitCode = 1;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;
    WaitForSingleObject(sei.hProcess, 60000);
    DWORD ec = 1;
    GetExitCodeProcess(sei.hProcess, &ec);
    CloseHandle(sei.hProcess);
    exitCode = ec;
    return true;
}

bool restartAsAdmin() {
    std::wstring exe = getExePath();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = L"--from-elevation";
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei)) {
        if (sei.hProcess) CloseHandle(sei.hProcess);
        return true;
    }
    return false;
}

std::wstring exeVersionString() {
    return L"1.0.0-beta11";
}
