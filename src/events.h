#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <cstdint>

// Window messages used between worker threads and the UI.
constexpr UINT kMsgServerEvent = WM_APP + 10;
constexpr UINT kMsgConnectResult = WM_APP + 11;
constexpr UINT kMsgViewerClosed = WM_APP + 12;
constexpr UINT kMsgClientFrame = WM_APP + 20;
constexpr UINT kMsgClientClosed = WM_APP + 21;
constexpr UINT kMsgClientClipboard = WM_APP + 22;
constexpr UINT kMsgClientTransfer = WM_APP + 23;
constexpr UINT kMsgClientNotice = WM_APP + 24;
constexpr UINT kMsgClientCursor = WM_APP + 25;
constexpr UINT kMsgClientSessionInfo = WM_APP + 26;
constexpr UINT kMsgClientReconnect = WM_APP + 27;
constexpr UINT kMsgClientUdp = WM_APP + 29; // wParam: 1 = picture over UDP, 0 = over TCP
constexpr UINT kMsgTray = WM_APP + 30;
constexpr UINT kMsgEditEnter = WM_APP + 31;
constexpr UINT kMsgBlockerEmergency = WM_APP + 41;

enum class ServerEventType {
    Log,
    SessionStarted,
    SessionEnded,
    IncomingClipboard,
    Transfer,
    TargetChanged,
    EmergencyUnblock,
};

struct ServerEvent {
    ServerEventType type = ServerEventType::Log;
    int level = 0;              // 0 info, 1 success, 2 warning, 3 error
    std::wstring text;          // main text / file name / client label
    std::wstring detail;        // secondary text / path / reason
    uint64_t cur = 0;
    uint64_t total = 0;
    bool done = false;
    bool failed = false;
    int direction = 0;          // 1 = incoming (to host), 2 = outgoing (from host)
};

struct ClientTransferEvent {
    bool outgoing = false;
    bool done = false;
    bool failed = false;
    bool rejected = false;
    std::wstring name;
    std::wstring text;
    uint64_t cur = 0;
    uint64_t total = 0;
};
