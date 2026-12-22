#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

std::string utf8(const std::wstring& w);
std::wstring wide(const std::string& s);
std::wstring getExePath();
std::wstring getExeDir();
std::wstring getAppDataDir();
// Service only: settings and log go to dir, and secrets are tied to the machine instead of the user (dir must be
// readable by administrators only).
void setServiceDataDir(const std::wstring& dir);
std::wstring getReceivedDir(HANDLE userToken = nullptr);
void appendLogFile(const std::wstring& line);
std::string nowTimeStringUtf8();
std::string getComputerNameUtf8();
std::string getUserNameUtf8();
std::string generatePassword(int len = 12);
std::wstring formatBytes(uint64_t bytes);
std::wstring formatDuration(uint64_t seconds);
std::wstring formatClock();
std::wstring sanitizeFileName(const std::wstring& name);

std::string protectSecret(const std::string& plain);
std::string unprotectSecret(const std::string& stored);

struct Config {
    int port = 47890;
    int fps = 60;
    int viewerFps = 0; // asked for when viewing another computer; 0 = whatever that computer is set to
    bool viewerUdp = false; // ask for the picture over UDP when viewing another computer
    int monitor = 0; // -1 = all monitors (GDI), 0 = primary monitor (DXGI when available)
    bool requireApproval = false;
    bool blockLocalInput = false;
    bool autoStartServer = true;
    bool rememberClientPassword = false;
    bool clipboardSync = true;
    bool keepAwake = true;
    bool gpuEncode = false;
    bool sharp = true;
    bool nativeResolution = false;
    std::string hostPassword;
    std::string lastHost;
    int lastPort = 47890;
    std::string lastPassword; // plaintext in memory, DPAPI in file
    // Last computer that accepted a connection (lastHost is whatever was typed last, even if it failed).
    std::string recentName; // as reported by that computer
    std::string recentHost;
    int recentPort = 47890;
    std::string recentPassword; // only with rememberClientPassword; DPAPI in file

    void setRecent(const std::string& name, const std::string& host, int port, const std::string& password);
    // Password to reconnect with: the one in the form when it was typed for that computer and is newer than
    // the saved one (or nothing is saved). Never one typed for another computer. Empty = has to be asked.
    std::string recentPasswordFor(const std::string& formHost, int formPort, const std::string& formPassword, bool edited) const;

    void load();
    void save() const;
    // Host settings handed to the elevated installer through a private pipe (the password is in plain text).
    std::string toServiceText() const;
    bool fromServiceText(const std::string& text);
};

struct NetAddress {
    std::string ip;
    std::wstring adapter;
    bool preferred = false;
};
std::vector<NetAddress> getLocalIPv4Addresses();

bool isRemoteSession();
bool isConsoleSession();
bool isAdmin();

// Shows a UAC prompt, runs the command elevated, waits and returns exit code.
bool runElevatedAndWait(const std::wstring& file, const std::wstring& params, DWORD& exitCode);
bool restartAsAdmin();

std::wstring exeVersionString();
