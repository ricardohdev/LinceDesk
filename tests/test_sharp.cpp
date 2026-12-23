// Exact picture for CAD: a synthetic drawing with thin colored lines goes through a real session, optionally over a
// relay that imitates a slow network, and the client's picture is compared with the original pixel by pixel.
#include "../src/net.h"
#include "../src/server.h"
#include "../src/client.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

static int gFailures = 0;
static int gFps = 30;
static void expect(bool ok, const char* what) {
    printf("%s %s\n", ok ? "[OK]" : "[FAIL]", what);
    if (!ok) ++gFailures;
}
static void scene(const wchar_t* mode) { SetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAD", mode); }

// One-connection TCP relay; server -> client is limited to mbps.
struct Relay {
    SOCKET listener = INVALID_SOCKET, a = INVALID_SOCKET, b = INVALID_SOCKET;
    std::thread up, down;
    std::atomic<uint64_t> bytes{0};
    bool start(uint16_t port, uint16_t to, double mbps) {
        std::wstring e;
        listener = net::tcpListen(port, e);
        if (listener == INVALID_SOCKET) return false;
        up = std::thread([=, this] {
            a = accept(listener, nullptr, nullptr);
            std::wstring er;
            b = net::tcpConnect("127.0.0.1", to, 3000, er);
            net::setNoDelay(a, true); net::setNoDelay(b, true);
            int small = 64 * 1024;
            setsockopt(b, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&small), sizeof(small));
            setsockopt(a, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&small), sizeof(small));
            down = std::thread([=, this] {
                char buf[8192];
                uint64_t next = net::nowUs();
                for (int n; (n = recv(b, buf, sizeof(buf), 0)) > 0;) {
                    if (mbps > 0) {
                        next = std::max(next, net::nowUs()) + uint64_t(n * 8 / mbps);
                        while (net::nowUs() < next) Sleep(next - net::nowUs() > 1500 ? 1 : 0);
                    }
                    bytes += uint64_t(n);
                    if (send(a, buf, n, 0) <= 0) break;
                }
                ::shutdown(a, SD_BOTH);
            });
            char buf[8192];
            for (int n; (n = recv(a, buf, sizeof(buf), 0)) > 0;) if (send(b, buf, n, 0) <= 0) break;
            ::shutdown(b, SD_BOTH);
        });
        return true;
    }
    ~Relay() {
        closesocket(listener);
        if (up.joinable()) up.join();
        if (down.joinable()) down.join();
        net::closeSocket(a); net::closeSocket(b);
    }
};

static void run(double mbps, bool sharp, uint16_t port, bool gpu = false, int udpLoss = -1) {
    printf("\n--- %s, nitidez %s%s\n", mbps > 0 ? (std::to_string(int(mbps)) + " Mbps").c_str() : "rede local livre", sharp ? "ligada" : "desligada", gpu ? ", placa de video" : udpLoss >= 0 ? (", UDP com perda de " + std::to_string(udpLoss) + "%").c_str() : "");
    const int W = 1920, H = 1080;
    ScreenCapturer ref;
    std::wstring err;
    scene(L"still");
    ref.init(RECT{ 0, 0, W, H }, err);
    ref.grab();

    Server server;
    ServerOptions opt;
    opt.port = port;
    opt.password = "nitidez-123";
    opt.fps = gFps;
    opt.monitorConfig = 0;
    opt.keepAwake = false;
    opt.sharp = sharp;
    opt.gpuEncode = gpu;
    if (!server.start(opt, nullptr, err)) { expect(false, "server start"); return; }
    {
        Relay relay;
        relay.start(uint16_t(port + 1), port, mbps);
        ClientSession c;
        ClientSessionInfo info;
        if (!c.connectTo("127.0.0.1", uint16_t(port + 1), opt.password, info, err)) { expect(false, "connect"); server.stop(); return; }
        std::atomic<int> frames{0};
        ClientCallbacks cb;
        cb.onFrame = [&] { ++frames; };
        std::atomic<int> udpState{-1};
        cb.onUdp = [&](bool on) { udpState = on ? 1 : 0; };
        c.setNv12Output(true);
        c.start(cb);
        if (udpLoss >= 0) { // the relay only sees TCP; UDP goes straight to the server
            udp::testLossPercent = udpLoss;
            c.setUdp(true);
            for (int i = 0; i < 500 && udpState != 1; ++i) Sleep(10);
            expect(udpState == 1, "UDP comes into use");
        }

        // Wrong pixels and mean error per channel against the still drawing.
        auto compare = [&](double& mean) {
            std::shared_ptr<const std::vector<uint8_t>> p;
            int w = 0, h = 0, t = 0;
            if (!c.snapshotFrame(p, w, h, t) || w != W || h != H) { mean = 255; return size_t(W) * H; }
            size_t wrong = 0;
            uint64_t sum = 0;
            const uint8_t* r = ref.data();
            for (size_t i = 0; i < size_t(W) * H * 4; i += 4) {
                const int d = std::abs(r[i] - (*p)[i]) + std::abs(r[i + 1] - (*p)[i + 1]) + std::abs(r[i + 2] - (*p)[i + 2]);
                wrong += d != 0;
                sum += uint64_t(d);
            }
            mean = double(sum) / (double(W) * H * 3);
            return wrong;
        };
        auto untilExact = [&](int ms) {
            const uint64_t t0 = net::nowMs();
            double mean = 0;
            while (net::nowMs() - t0 < uint64_t(ms)) {
                if (compare(mean) == 0) return int(net::nowMs() - t0);
                Sleep(15);
            }
            return -1;
        };
        auto measure = [&](const wchar_t* mode, const char* name, int ms, int* typicalMs = nullptr) {
            scene(mode);
            Sleep(700);
            const int f0 = frames;
            const uint64_t b0 = relay.bytes, t0 = net::nowMs();
            std::vector<int> seen;
            while (net::nowMs() - t0 < uint64_t(ms)) { seen.push_back(c.latencyMs()); Sleep(50); }
            std::sort(seen.begin(), seen.end());
            const int worst = seen.empty() ? 0 : seen.back(), typical = seen.empty() ? 0 : seen[seen.size() / 2];
            const double s = double(net::nowMs() - t0) / 1000.0, fps = (frames - f0) / s;
            printf("      %s: %.1f fps, %.1f Mbps, latencia tipica %d ms, maxima %d ms\n", name, fps, double(relay.bytes - b0) * 8 / 1e6 / s, typical, worst);
            if (typicalMs) *typicalMs = typical;
            return fps;
        };

        const uint64_t w0 = net::nowMs();
        while (frames == 0 && net::nowMs() - w0 < 5000) Sleep(10);
        double mean = 0;
        if (sharp) {
            const int first = untilExact(8000);
            printf("      imagem exata %d ms depois de abrir\n", first);
            expect(first >= 0, "still drawing is exact");
        } else {
            Sleep(2500);
            const size_t wrong = compare(mean);
            printf("      parada: %.1f%% dos pixels diferentes, erro medio %.2f\n", 100.0 * double(wrong) / (double(W) * H), mean);
        }
        const uint64_t crossBytes = relay.bytes, crossT0 = net::nowMs();
        measure(L"cross", "cursor em cruz", 2500);
        if (sharp && mbps == 0 && udpLoss < 0) {
            const double crossMbps = double(relay.bytes - crossBytes) * 8 / 1000 / double(net::nowMs() - crossT0);
            expect(crossMbps < 12, "a moving crosshair costs little");
        }
        if (sharp) {
            scene(L"still");
            expect(untilExact(8000) >= 0, "exact again after the crosshair");
        }
        const double panFps = measure(L"pan", "pan", 3000);
        if (sharp && mbps > 0) { // the bitrate had time to adapt: input must not wait behind a standing queue
            int typical = 0; // a queue that stays shows in most samples; a single late ping on a busy machine does not count
            measure(L"pan", "pan continuado", 6500, &typical);
            expect(typical < 110, "no standing queue on a slow network");
        }
        scene(L"still");
        if (sharp) {
            const int again = untilExact(8000);
            printf("      imagem exata %d ms depois do pan\n", again);
            expect(again >= 0, "exact again after panning");
            expect(panFps > (mbps > 0 ? 8 : 15), "panning keeps moving");
        }
        // Turning the option off and on in the session must not leave a stale picture.
        if (sharp && mbps == 0) {
            server.setSharp(false);
            Sleep(500);
            server.setSharp(true);
            expect(untilExact(5000) >= 0, "exact after switching off and on");
        }
        if (udpLoss >= 0) {
            const uint64_t tcpBytes = relay.bytes;
            measure(L"cross", "cursor em cruz, bytes do TCP", 1500);
            expect(relay.bytes - tcpBytes < 60000, "the picture does not use TCP");
            c.setUdp(false); // while the picture is moving
            for (int i = 0; i < 300 && udpState != 0; ++i) Sleep(10);
            expect(udpState == 0, "UDP turned off");
            measure(L"cross", "de volta ao TCP", 1000);
            scene(L"still");
            expect(untilExact(8000) >= 0, "exact after going back to TCP");
        }
        c.close();
        udp::testLossPercent = 0;
    }
    server.stop();
}

int main(int argc, char** argv) {
    net::init();
    SetEnvironmentVariableW(L"LINCEDESK_SYNTHETIC_CAPTURE", L"1");
    MonitorDesc m;
    m.rect = { 0, 0, 1920, 1080 };
    m.primary = true;
    m.label = L"Desenho de teste";
    m.device = L"TESTE";
    setMonitorsForTest({ m });
    if (argc > 2) gFps = atoi(argv[2]);
    run(0, true, 47921);
    run(20, true, 47923);
    run(0, true, 47931, false, 3);
    if (argc > 1) { // comparison figures only
        run(0, false, 47925);
        run(20, false, 47927);
        run(0, true, 47929, true);
    }
    net::cleanup();
    printf(gFailures ? "\n%d FALHA(S)\n" : "\nNITIDEZ OK\n", gFailures);
    return gFailures ? 1 : 0;
}
