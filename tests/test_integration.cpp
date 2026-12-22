#include "../src/net.h"
#include "../src/server.h"
#include "../src/client.h"
#include "../src/common.h"
#include "../src/input.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

static std::mutex gEvMx;
static std::vector<ServerEvent> gEvents;
static std::atomic<int> gIncomingClipboard{0};
static std::wstring gClipboardText;

static LRESULT CALLBACK testWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == kMsgServerEvent) {
        auto* ev = reinterpret_cast<ServerEvent*>(l);
        {
            std::lock_guard<std::mutex> lk(gEvMx);
            gEvents.push_back(*ev);
        }
        delete ev;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

template <typename F>
static bool waitFor(F pred, int timeoutMs) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        pump();
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pump();
    return pred();
}

static std::vector<ServerEvent> eventsSnapshot() {
    std::lock_guard<std::mutex> lk(gEvMx);
    return gEvents;
}

static std::wstring makeTempFile(const std::wstring& name, size_t size) {
    std::wstring path = getAppDataDir() + L"\\" + name;
    std::ofstream f(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    uint32_t x = 123456789;
    std::vector<char> buf(size);
    for (size_t i = 0; i < size; ++i) { x = x * 1664525u + 1013904223u; buf[i] = char(x >> 24); }
    f.write(buf.data(), buf.size());
    return path;
}

static uint64_t fileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return UINT64_MAX;
    return (uint64_t(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

static std::atomic<int> gProbeClicks{0};

static LRESULT CALLBACK probeWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_LBUTTONDOWN) ++gProbeClicks;
    return DefWindowProcW(h, m, w, l);
}

// Runs in a child process with the rights of a normal program, while a window of the elevated test is in front.
// Exit code: 0x100 + 1 (blocked window detected) + 2 (SendInput reported success) + 4 (a click reached our own window).
static int blockedInputProbe() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = probeWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"LinceDeskProbe";
    RegisterClassW(&wc);
    HWND own = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP, 300, 300, 200, 200, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(own, SW_SHOWNOACTIVATE);
    pump();
    int result = 0x100;
    if (input::inputBlocked() == input::Blocked::AdminWindow) result |= 1;
    const RECT screen{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    const auto at = [](int v, LONG size) { return uint16_t(v * 65535 / (size - 1)); };
    const uint16_t nx = at(400, screen.right), ny = at(400, screen.bottom);
    if (input::injectMouse(proto::MOUSE_DOWN, proto::BTN_LEFT, 0, nx, ny, screen)) result |= 2;
    input::injectMouse(proto::MOUSE_UP, proto::BTN_LEFT, 0, nx, ny, screen);
    if (waitFor([] { return gProbeClicks.load() > 0; }, 1000)) result |= 4;
    DestroyWindow(own);
    return result;
}

// Starts this test again with medium integrity, like a program opened without "run as administrator".
static int runProbeWithoutRights() {
    HANDLE self = nullptr, token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self)) return -1;
    const BOOL dup = DuplicateTokenEx(self, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &token);
    CloseHandle(self);
    if (!dup) return -1;
    BYTE sidBuf[SECURITY_MAX_SID_SIZE];
    DWORD sidSize = sizeof(sidBuf);
    CreateWellKnownSid(WinMediumLabelSid, nullptr, sidBuf, &sidSize);
    TOKEN_MANDATORY_LABEL label{};
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = sidBuf;
    DWORD code = DWORD(-1);
    if (SetTokenInformation(token, TokenIntegrityLevel, &label, sizeof(label) + sidSize)) {
        std::wstring cmd = L"\"" + getExePath() + L"\" --blocked-input-probe";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessAsUserW(token, nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            waitFor([&] { return WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0; }, 10000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            printf("      CreateProcessAsUser: erro %lu\n", GetLastError());
        }
    }
    CloseHandle(token);
    return int(code);
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--blocked-input-probe") == 0) return blockedInputProbe();
    net::init();

    WNDCLASSW wc{};
    wc.lpfnWndProc = testWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"LinceDeskTestSink";
    RegisterClassW(&wc);
    HWND sink = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);

    int failures = 0;
    auto expect = [&](bool cond, const char* what) {
        if (cond) printf("[OK] %s\n", what);
        else { printf("[FAIL] %s\n", what); ++failures; }
    };

    // Input that Windows drops because a window with more rights is in front.
    expect(!input::hasMoreRights(GetCurrentProcessId()), "own process does not block input");
    if (!isAdmin()) {
        printf("[--] sem administrador: teste do bloqueio de cliques pulado\n");
    } else {
        HWND front = CreateWindowExW(0, L"STATIC", L"Janela de administrador", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 600, 100, 300, 200, nullptr, nullptr, wc.hInstance, nullptr);
        SetForegroundWindow(front);
        const bool inFront = waitFor([&] { return GetForegroundWindow() == front; }, 2000);
        expect(input::inputBlocked() != input::Blocked::AdminWindow, "a window with the same rights does not block input");
        const int r = runProbeWithoutRights();
        printf("      na frente=%d, resultado=0x%x: detectado=%d, SendInput ok=%d, clique chegou=%d\n", int(inFront), unsigned(r), r & 1, (r >> 1) & 1, (r >> 2) & 1);
        expect(inFront && r >= 0x100 && r < 0x108, "probe without administrator rights ran");
        expect((r & 1) != 0, "administrator window in front is detected");
        DestroyWindow(front);
    }

    Server server;
    ServerOptions opt;
    opt.port = 47901;
    opt.password = "senha-teste-123";
    opt.fps = 30;
    opt.monitorConfig = 0;
    std::wstring err;
    bool started = server.start(opt, sink, err);
    expect(started, "server start");
    if (!started) { printf("erro: %ls\n", err.c_str()); return 1; }

    // Wrong password should fail.
    {
        ClientSession bad;
        ClientSessionInfo info; std::wstring e;
        bool ok = bad.connectTo("127.0.0.1", 47901, "senha-errada", info, e);
        expect(!ok, "wrong password rejected");
        printf("      motivo: %ls\n", e.c_str());
        Sleep(350); // the server keeps the slot briefly after a failed auth (anti brute-force delay)
    }

    // Unauthenticated connections must not take the session slot, not even when they trickle bytes forever.
    std::wstring rawErr;
    std::vector<SOCKET> idle;
    for (int i = 0; i < 3; ++i) {
        SOCKET s = net::tcpConnect("127.0.0.1", 47901, 2000, rawErr);
        uint8_t hello[proto::kCHelloSize] = { 'L', 'N', 'C', '1', uint8_t(proto::kVersion), 0 };
        net::sendAll(s, hello, sizeof(hello));
        idle.push_back(s);
    }
    std::atomic<int> trickleMs{-1};
    std::thread trickler([&] {
        std::wstring te;
        SOCKET s = net::tcpConnect("127.0.0.1", 47901, 2000, te);
        const uint64_t t0 = net::nowMs();
        net::setTimeouts(s, 500, 500);
        char b = 'L', in = 0;
        while (net::nowMs() - t0 < 15000) {
            send(s, &b, 1, 0);
            int n = recv(s, &in, 1, 0); // times out after 500 ms while the server keeps the connection open
            if (n == 0 || (n < 0 && WSAGetLastError() != WSAETIMEDOUT)) { trickleMs = int(net::nowMs() - t0); break; }
        }
        net::closeSocket(s);
    });
    Sleep(150);

    // Connect for real.
    auto client = std::make_shared<ClientSession>();
    ClientSessionInfo info; std::wstring cerr;
    bool cok = client->connectTo("127.0.0.1", 47901, "senha-teste-123", info, cerr);
    expect(cok, "client connect + auth");
    if (!cok) { printf("erro: %ls\n", cerr.c_str()); server.stop(); return 1; }
    printf("      host=%ls, targets=%zu, current=%d, fps=%d, flags=%u\n", info.hostName.c_str(), info.targets.size(), info.currentTarget, info.fps, info.flags);
    expect(!info.targets.empty(), "session info targets");

    std::atomic<int> frames{0};
    std::atomic<bool> remoteClosed{false};
    std::wstring closedReason;
    std::mutex cbMx;
    std::vector<ClientTransferEvent> ctransfers;
    std::wstring remoteClip; bool gotRemoteClip = false;

    ClientCallbacks cbs;
    cbs.onFrame = [&] { frames.fetch_add(1); };
    cbs.onClipboard = [&](const std::wstring& t) { std::lock_guard<std::mutex> lk(cbMx); remoteClip = t; gotRemoteClip = true; };
    cbs.onClosed = [&](const std::wstring& r) { std::lock_guard<std::mutex> lk(cbMx); closedReason = r; remoteClosed = true; };
    cbs.onTransfer = [&](const ClientTransferEvent& ev) { std::lock_guard<std::mutex> lk(cbMx); ctransfers.push_back(ev); };
    std::atomic<int> notices{0}, cursors{0}, infoTargets{0}, infoFps{0};
    cbs.onNotice = [&](const std::wstring&) { notices.fetch_add(1); };
    cbs.onCursor = [&](const ClientCursor&) { cursors.fetch_add(1); };
    cbs.onSessionInfo = [&](const ClientSessionInfo& i) { infoTargets = int(i.targets.size()); infoFps = i.fps; };
    client->start(cbs);

    expect(waitFor([&] { return frames.load() > 0; }, 5000), "received video frames");
    waitFor([&] { return frames.load() >= 10; }, 3000);
    int fw = 0, fh = 0;
    bool fs = client->frameSize(fw, fh);
    printf("      frame %dx%d, frames=%d, fps=%.1f, rtt=%d ms, clientAlive=%d\n", fw, fh, frames.load(), client->fps(), client->latencyMs(), (int)client->isAlive());
    for (auto& ev : eventsSnapshot()) printf("      [srv ev type=%d level=%d] %ls | %ls\n", (int)ev.type, ev.level, ev.text.c_str(), ev.detail.c_str());
    expect(fs && fw > 0 && fh > 0, "frame buffer dimensions valid");
    {
        // The picture must really be decoded (H.264 path), not just counted: a real desktop is never all black.
        std::shared_ptr<const std::vector<uint8_t>> snap;
        int sw = 0, sh = 0, st = 0;
        size_t lit = 0;
        if (client->snapshotFrame(snap, sw, sh, st) && snap) {
            for (size_t i = 0; i + 3 < snap->size(); i += 4 * 97) {
                if ((*snap)[i] > 16 || (*snap)[i + 1] > 16 || (*snap)[i + 2] > 16) ++lit;
            }
        }
        printf("      pixels amostrados com conteudo: %zu\n", lit);
        expect(lit > 100, "decoded picture has real content");
    }

    expect(waitFor([&] { return server.hasClient(); }, 1000), "server reports active client");
    printf("      server sees client='%ls' ip='%ls'\n", server.clientName().c_str(), server.clientIp().c_str());

    expect(waitFor([&] { return cursors.load() > 0; }, 2000), "client received the pointer shape");
    {
        auto rate = [&] { Sleep(400); const int f0 = frames; const uint64_t t0 = net::nowMs(); Sleep(1500); return double(frames - f0) * 1000 / double(net::nowMs() - t0); };
        expect((info.flags & proto::SF_SET_FPS) != 0, "server offers changing the frame rate");
        SetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAPTURE", L"1"); // something that always moves
        MonitorDesc sm; sm.rect = { 0, 0, 1280, 720 }; sm.primary = true; sm.label = L"Movimento"; sm.device = L"MOV";
        setMonitorsForTest({ sm });
        int rw = 0, rh = 0;
        waitFor([&] { return client->frameSize(rw, rh) && rw == 1280; }, 5000);
        client->requestFps(15);
        expect(waitFor([&] { return infoFps.load() == 15; }, 2000), "host confirms the new frame rate");
        const double slow = rate();
        client->requestFps(60);
        waitFor([&] { return infoFps.load() == 60; }, 2000);
        const double fast = rate();
        printf("      15 fps pedidos: %.1f; 60 fps pedidos: %.1f\n", slow, fast);
        expect(slow > 8 && slow < 19, "15 fps applied during the session");
        expect(fast > 25, "60 fps applied during the session");
        client->requestFps(30);
        waitFor([&] { return infoFps.load() == 30; }, 2000);
        SetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAPTURE", nullptr);
        setMonitorsForTest({});
        expect(waitFor([&] { return client->frameSize(rw, rh) && rw == fw && rh == fh; }, 5000), "back to the real screen");
    }
    client->sendSas();
    expect(waitFor([&] { return notices.load() > 0; }, 2000), "client told that Ctrl+Alt+Del is not available");
    {
        // Host display switched off / resolution changed during the session: the stream must follow.
        MonitorDesc m;
        m.rect = { 0, 0, 800, 600 };
        m.primary = true;
        m.label = L"Monitor de teste";
        m.device = L"TESTE";
        server.setGpuEncode(true); // switching encoders mid-session must be seamless, with or without a capable card
        setMonitorsForTest({ m });
        int nw = 0, nh = 0;
        expect(waitFor([&] { return client->frameSize(nw, nh) && nw == 800 && nh == 600; }, 5000), "stream follows a resolution change");
        expect(infoTargets.load() == 1, "client received the new monitor list");
        m.rect = { 0, 0, 2560, 1440 };
        setMonitorsForTest({ m });
        expect(waitFor([&] { return client->frameSize(nw, nh) && nw == 1920 && nh == 1080; }, 5000), "large screen is reduced to 1080p by default");
        server.setNativeResolution(true);
        expect(waitFor([&] { return client->frameSize(nw, nh) && nw == 2560 && nh == 1440; }, 5000), "native resolution can be turned on mid-session");
        server.setNativeResolution(false);
        expect(waitFor([&] { return client->frameSize(nw, nh) && nw == 1920 && nh == 1080; }, 5000), "and off again");
        setMonitorsForTest({});
        expect(waitFor([&] { return client->frameSize(nw, nh) && nw == fw && nh == fh; }, 5000), "stream returns to the original resolution");
        server.setGpuEncode(false);
        for (auto& ev : eventsSnapshot())
            if (ev.text.find(L"H.264 via") != std::wstring::npos) printf("      %ls\n", ev.text.c_str());
    }

    // Busy rejection while first client connected.
    {
        ClientSession second;
        ClientSessionInfo i2; std::wstring e2;
        bool ok = second.connectTo("127.0.0.1", 47901, "senha-teste-123", i2, e2);
        expect(!ok && second.hostBusy() && second.canRetry(), "second client rejected as busy");
        printf("      motivo: %ls\n", e2.c_str());
    }

    server.setClipboardEnabled(false);
    expect(!server.sendClipboardUtf8("nao enviar"), "clipboard sharing can be turned off");
    server.setClipboardEnabled(true);

    // Clipboard host -> client.
    expect(server.sendClipboardUtf8("Ola do servidor: acentuacao \xC3\xA7\xC3\xA3o"), "server send clipboard");
    expect(waitFor([&] { std::lock_guard<std::mutex> lk(cbMx); return gotRemoteClip; }, 2000) && remoteClip == L"Ola do servidor: acentuacao ção", "client received clipboard");

    // Clipboard client -> host (server event).
    client->sendClipboardUtf8("Resposta do cliente ção");
    bool gotClipEv = waitFor([&] {
        for (auto& ev : eventsSnapshot()) if (ev.type == ServerEventType::IncomingClipboard && ev.text == L"Resposta do cliente ção") return true;
        return false;
    }, 2000);
    expect(gotClipEv, "server received clipboard event");

    // File client -> host.
    std::wstring upPath = makeTempFile(L"lince_test_up.bin", 250000);
    std::wstring upName = L"lince_test_up.bin";
    {
        // make unique source name to avoid colliding with earlier runs
        upName = L"lince_test_up_" + std::to_wstring(GetTickCount64()) + L".bin";
        std::wstring up2 = makeTempFile(upName, 250000);
        DeleteFileW(upPath.c_str());
        upPath = up2;
    }
    std::wstring sendErr;
    bool sendOk = client->sendFile(upPath, sendErr);
    expect(sendOk, "client sendFile offer");
    std::wstring receivedPath;
    bool upDone = waitFor([&] {
        for (auto& ev : eventsSnapshot()) {
            if (ev.type == ServerEventType::Transfer && ev.direction == 1 && ev.done && !ev.failed && ev.text == upName) {
                receivedPath = ev.detail; return true;
            }
        }
        return false;
    }, 10000);
    expect(upDone, "server received file complete");
    if (upDone) {
        printf("      arquivo salvo em: %ls\n", receivedPath.c_str());
        expect(fileSize(receivedPath) == 250000, "received file size matches");
        DeleteFileW(receivedPath.c_str());
    }
    DeleteFileW(upPath.c_str());

    // File host -> client.
    std::wstring downName = L"lince_test_down_" + std::to_wstring(GetTickCount64()) + L".bin";
    std::wstring downPath = makeTempFile(downName, 180000);
    std::wstring qerr;
    bool qok = server.queueOutgoingFile(downPath, qerr);
    expect(qok, "server queue outgoing file");
    bool downDone = waitFor([&] {
        std::lock_guard<std::mutex> lk(cbMx);
        for (auto& ev : ctransfers) if (!ev.outgoing && ev.done && !ev.failed && ev.name == downName) return true;
        return false;
    }, 10000);
    expect(downDone, "client received file complete");
    if (!downDone) {
        std::lock_guard<std::mutex> lk(cbMx);
        for (auto& ev : ctransfers) printf("      [ctransfer] out=%d done=%d failed=%d rej=%d cur=%llu/%llu name=%ls text=%ls\n", (int)ev.outgoing, (int)ev.done, (int)ev.failed, (int)ev.rejected, (unsigned long long)ev.cur, (unsigned long long)ev.total, ev.name.c_str(), ev.text.c_str());
    }
    {
        std::wstring expected = getReceivedDir() + L"\\" + downName;
        printf("      esperado em: %ls (existe=%d, tam=%llu)\n", expected.c_str(), (int)(fileSize(expected) != UINT64_MAX), (unsigned long long)fileSize(expected));
        expect(fileSize(expected) == 180000, "client saved file with correct size");
        DeleteFileW(expected.c_str());
    }
    DeleteFileW(downPath.c_str());

    // A larger file exercises flow control and the file threads; content must arrive intact.
    {
        const std::wstring name = L"lince_test_big_" + std::to_wstring(GetTickCount64()) + L".bin";
        const std::wstring path = makeTempFile(name, 20000000);
        std::wstring e, saved;
        expect(client->sendFile(path, e), "large file offered");
        expect(waitFor([&] {
            for (auto& ev : eventsSnapshot())
                if (ev.type == ServerEventType::Transfer && ev.direction == 1 && ev.done && !ev.failed && ev.text == name) { saved = ev.detail; return true; }
            return false;
        }, 20000), "large file received");
        auto slurp = [](const std::wstring& p) {
            std::ifstream f(std::filesystem::path(p), std::ios::binary);
            return std::vector<char>(std::istreambuf_iterator<char>(f), {});
        };
        expect(!saved.empty() && slurp(path) == slurp(saved), "large file content is identical");
        if (!saved.empty()) DeleteFileW(saved.c_str());
        DeleteFileW(path.c_str());
    }

    // Server-initiated disconnect.
    server.disconnectActive(L"Teste de encerramento");
    bool closed = waitFor([&] { std::lock_guard<std::mutex> lk(cbMx); return remoteClosed.load(); }, 3000);
    expect(closed, "client notified of server disconnect");
    if (closed) printf("      motivo recebido: %ls\n", closedReason.c_str());
    expect(closed && closedReason == L"Teste de encerramento", "disconnect reason delivered");
    expect(waitFor([&] { return !server.hasClient(); }, 3000), "server session cleaned up");

    // Password changed while the server is running must be applied immediately.
    server.setPassword("senha-nova-456");
    Sleep(400);
    {
        ClientSession oldPw;
        ClientSessionInfo i2; std::wstring e2;
        bool ok = oldPw.connectTo("127.0.0.1", 47901, "senha-teste-123", i2, e2);
        expect(!ok, "old password rejected after change");
        Sleep(350);
        auto cNew = std::make_shared<ClientSession>();
        ClientSessionInfo i3; std::wstring e3;
        bool ok2 = cNew->connectTo("127.0.0.1", 47901, "senha-nova-456", i3, e3);
        expect(ok2, "new password accepted immediately");
        if (ok2) {
            std::atomic<int> f2{0};
            ClientCallbacks cb2;
            cb2.onFrame = [&] { f2.fetch_add(1); };
            cNew->start(cb2);
            waitFor([&] { return f2.load() > 0; }, 3000);
            server.disconnectActive(L"Fim do teste de senha");
            waitFor([&] { return !server.hasClient(); }, 3000);
            cNew->close();
        } else {
            printf("      motivo: %ls\n", e3.c_str());
        }
    }

    client->close();
    trickler.join();
    printf("      conexao a conta-gotas derrubada em %d ms\n", trickleMs.load());
    expect(trickleMs.load() > 0 && trickleMs.load() < 11000, "trickling connection dropped by the handshake deadline");
    for (SOCKET& s : idle) net::closeSocket(s);
    server.stop();
    DestroyWindow(sink);
    net::cleanup();

    printf(failures == 0 ? "\nINTEGRACAO OK\n" : "\n%d FALHA(S)\n", failures);
    return failures ? 1 : 0;
}
