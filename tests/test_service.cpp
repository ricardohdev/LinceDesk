// Tests of the Windows service.
//   test_service                      agent only, as the current user; installs nothing
//   test_service --install <exe>      installs the service, connects, sends a file and removes it. Changes this computer
//                                     (Program Files, services, firewall), so it never runs over an existing
//                                     installation. Needs administrator rights (or a click on the UAC prompts).
#include "../src/net.h"
#include "../src/client.h"
#include "../src/service.h"
#include "../src/desktop.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

template <typename F>
static bool waitFor(F pred, int ms) {
    const uint64_t end = GetTickCount64() + uint64_t(ms);
    while (!pred()) {
        if (GetTickCount64() > end) return false;
        Sleep(50);
    }
    return true;
}

static int agentTest() {
    net::init();
    int failures = 0;
    auto expect = [&](bool ok, const char* what) {
        printf("%s %s\n", ok ? "[OK]" : "[FAIL]", what);
        if (!ok) ++failures;
        return ok;
    };
    const auto dir = std::filesystem::temp_directory_path() / (L"lince-agente-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directory(dir);
    setServiceDataDir(dir.wstring());

    Config cfg;
    cfg.port = 47914;
    cfg.fps = 30;
    cfg.monitor = -1;
    cfg.gpuEncode = true;
    cfg.hevc = true;
    cfg.requireApproval = true;
    cfg.hostPassword = "agente=teste-123";
    Config copy;
    expect(copy.fromServiceText(cfg.toServiceText()) && copy.port == 47914 && copy.fps == 30 && copy.monitor == -1 && copy.gpuEncode && copy.hevc &&
           copy.requireApproval && !copy.nativeResolution && copy.hostPassword == cfg.hostPassword, "settings survive the pipe format");
    Config bad;
    const std::string text = cfg.toServiceText();
    expect(!bad.fromServiceText(text.substr(0, text.size() - 5)), "truncated settings rejected");
    expect(!bad.fromServiceText("port=80\npassword=abcdefgh\nend\n"), "invalid port rejected");
    expect(!bad.fromServiceText("port=47914\npassword=abc\nend\n"), "short password rejected");

    cfg.requireApproval = false;
    cfg.monitor = 0;
    cfg.gpuEncode = false;
    cfg.hevc = false;
    cfg.save();
    {
        std::ifstream f(dir / "config.ini", std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(f)), {});
        expect(!saved.empty() && saved.find("agente=teste") == std::string::npos, "password not stored in plain text");
    }

    {
        Config c;
        c.setRecent("SALA\r\nport=1\t", "192.168.0.50", 47999, "senha-recente");
        expect(c.recentPassword.empty(), "recent password only kept when asked to");
        c.rememberClientPassword = true;
        c.port = 47914;
        c.hostPassword = cfg.hostPassword;
        c.setRecent("SALA\r\nport=1\t", "192.168.0.50", 47999, "senha-recente");
        c.save();
        Config l;
        l.load();
        expect(l.recentName == "SALAport=1" && l.recentHost == "192.168.0.50" && l.recentPort == 47999 &&
               l.recentPassword == "senha-recente" && l.port == 47914, "recent computer saved; its name cannot add settings");
        std::ifstream f(dir / "config.ini", std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(f)), {});
        expect(saved.find("senha-recente") == std::string::npos, "recent password not stored in plain text");

        expect(l.recentPasswordFor("192.168.0.50", 47999, "", false) == "senha-recente", "reconnect uses the saved password");
        expect(l.recentPasswordFor("192.168.0.50", 47999, "nova", true) == "nova", "password just typed replaces the saved one");
        expect(l.recentPasswordFor("192.168.0.50", 47999, "errada", false) == "senha-recente", "password already tried does not replace the saved one");
        expect(l.recentPasswordFor("192.168.0.51", 47999, "nova", true) == "senha-recente", "password typed for another computer is not used");
        l.recentPassword.clear();
        expect(l.recentPasswordFor("192.168.0.50", 47999, "digitada", false) == "digitada", "nothing saved: the form password is kept");
        expect(l.recentPasswordFor("192.168.0.51", 47999, "digitada", true).empty(), "nothing saved and another computer: asks");
    }
    cfg.save();

    desktop::enableFollow();
    expect(!desktop::sync(), "already on the input desktop");
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<int> agentCode{-1};
    std::thread agent([&] { agentCode = service::runAgent(stop); });

    ClientSession client;
    ClientSessionInfo info;
    std::wstring err;
    const bool connected = waitFor([&] { return client.connectTo("127.0.0.1", 47914, cfg.hostPassword, info, err); }, 8000);
    if (!expect(connected, "agent accepts the password")) printf("      %s\n", utf8(err).c_str());
    if (connected) {
        std::atomic<int> frames{0};
        ClientCallbacks cb;
        cb.onFrame = [&] { ++frames; };
        client.start(cb);
        expect(waitFor([&] { return frames.load() > 0; }, 8000), "frame received from the agent");
        // Only SYSTEM may ask for the user's token, so here the agent has nobody to save the file for.
        const std::wstring name = L"lince-agente-" + std::to_wstring(GetCurrentProcessId()) + L".bin";
        { std::ofstream f(dir / name, std::ios::binary); f << std::string(5000, 'x'); }
        const std::wstring received = getReceivedDir() + L"\\" + name;
        client.sendFile((dir / name).wstring(), err);
        Sleep(1000);
        if (!desktop::UserScope().ok()) {
            expect(GetFileAttributesW(received.c_str()) == INVALID_FILE_ATTRIBUTES &&
                   GetFileAttributesW((received + L".part").c_str()) == INVALID_FILE_ATTRIBUTES, "file refused without a user to own it");
        }
        client.close();
    }
    SetEvent(stop);
    agent.join();
    CloseHandle(stop);
    expect(agentCode == 0, "agent stops when asked");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    net::cleanup();
    printf(failures ? "\n%d FALHA(S)\n" : "\nAGENTE OK\n", failures);
    return failures ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc == 1) return agentTest();
    if (argc < 3 || strcmp(argv[1], "--install") != 0) {
        printf("uso: test_service --install caminho\\LinceDesk.exe\n");
        return 2;
    }
    if (service::state() != service::State::NotInstalled) {
        printf("O servico ja esta instalado neste computador; nada foi feito.\n");
        return 2;
    }
    net::init();
    int failures = 0;
    auto expect = [&](bool ok, const char* what) {
        printf("%s %s\n", ok ? "[OK]" : "[FAIL]", what);
        if (!ok) ++failures;
        return ok;
    };
    const std::wstring exe = std::filesystem::absolute(argv[2]).wstring();
    Config cfg;
    cfg.port = 47913;
    cfg.fps = 30;
    cfg.hostPassword = "servico-teste-123";
    std::wstring msg;
    const bool installed = expect(service::install(exe, cfg, msg), "install");
    printf("      %s\n", utf8(msg).c_str());
    if (installed) {
        expect(service::state() == service::State::Running, "service running");
        expect(service::installedMatches(exe), "program copied to Program Files");

        ClientSession client;
        ClientSessionInfo info;
        std::wstring err;
        const bool connected = waitFor([&] { return client.connectTo("127.0.0.1", 47913, cfg.hostPassword, info, err); }, 25000);
        if (!expect(connected, "agent accepts the password")) printf("      %s\n", utf8(err).c_str());
        if (connected) {
            std::atomic<int> frames{0};
            ClientCallbacks cb;
            cb.onFrame = [&] { ++frames; };
            client.start(cb);
            expect(waitFor([&] { return frames.load() > 0; }, 10000), "frame received from the agent");

            const std::wstring name = L"lince-servico-" + std::to_wstring(GetCurrentProcessId()) + L".bin";
            const std::wstring src = (std::filesystem::temp_directory_path() / name).wstring();
            { std::ofstream f(std::filesystem::path(src), std::ios::binary); f << std::string(200000, 'x'); }
            const std::wstring dst = getReceivedDir() + L"\\" + name;
            expect(client.sendFile(src, err), "file offered");
            // Only true when the test runs as the user logged on to the physical screen.
            if (isConsoleSession()) {
                std::error_code ec;
                expect(waitFor([&] { return std::filesystem::file_size(dst, ec) == 200000 && !ec; }, 10000),
                       "file saved in the user's Downloads");
            } else {
                printf("      sessao diferente da tela fisica: destino do arquivo nao verificado\n");
            }
            client.close();
            DeleteFileW(src.c_str());
            DeleteFileW(dst.c_str());
        }

        cfg.hostPassword = "servico-teste-456";
        expect(service::install(exe, cfg, msg), "settings applied to the running service");
        ClientSession again;
        expect(waitFor([&] { return again.connectTo("127.0.0.1", 47913, cfg.hostPassword, info, err); }, 25000), "new password accepted");
        again.close();
        ClientSession old;
        expect(!old.connectTo("127.0.0.1", 47913, "servico-teste-123", info, err), "old password rejected");
    }
    if (service::state() != service::State::NotInstalled || installed) {
        expect(service::remove(exe, msg), "remove");
        printf("      %s\n", utf8(msg).c_str());
        expect(waitFor([] { return service::state() == service::State::NotInstalled; }, 5000), "service gone");
        expect(GetFileAttributesW(service::installedExe().c_str()) == INVALID_FILE_ATTRIBUTES, "program removed");
    }
    net::cleanup();
    printf(failures ? "\n%d FALHA(S)\n" : "\nSERVICO OK\n", failures);
    return failures ? 1 : 0;
}
