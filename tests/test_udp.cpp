// UDP picture path: encryption, replay, loss, reordering with TCP, blocked networks. Both ends run in this process,
// over real sockets, and udp::testLossPercent throws datagrams away.
#include "../src/udp.h"
#include "../src/crypto.h"
#include <mmsystem.h>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <random>

static int gFailures = 0;
static void expect(bool ok, const char* what) {
    printf("%s %s\n", ok ? "[OK]" : "[FAIL]", what);
    if (!ok) ++gFailures;
}

static net::HandshakeKeys testKeys() {
    uint8_t a[32], b[32];
    crypto::randomBytes(a, 32);
    crypto::randomBytes(b, 32);
    net::HandshakeKeys hk{};
    net::deriveHandshakeKeys("senha-udp", a, b, hk);
    return hk;
}

static void testCipher() {
    const net::HandshakeKeys hk = testKeys();
    expect(memcmp(hk.udpS2C, hk.encS2C, 32) != 0 && memcmp(hk.udpC2S, hk.encC2S, 32) != 0 && memcmp(hk.udpS2C, hk.udpC2S, 32) != 0,
           "UDP has keys of its own");
    udp::Cipher host, client;
    expect(host.init(hk.udpS2C, hk.udpNonceS2C, hk.udpC2S, hk.udpNonceC2S) && client.init(hk.udpC2S, hk.udpNonceC2S, hk.udpS2C, hk.udpNonceS2C), "keys accepted");
    expect(!host.init(hk.udpS2C, hk.udpNonceS2C, hk.udpC2S, hk.udpNonceC2S), "a cipher never restarts its sequence");
    std::vector<std::vector<uint8_t>> sent(6000);
    std::vector<uint8_t> plain(100, 7), out;
    for (auto& d : sent) host.seal(plain.data(), plain.size(), d);
    expect(client.open(sent[1].data(), sent[1].size(), out) && out == plain, "datagram opens");
    expect(client.open(sent[0].data(), sent[0].size(), out), "an older one is accepted once");
    expect(!client.open(sent[0].data(), sent[0].size(), out) && !client.open(sent[1].data(), sent[1].size(), out), "repeats are refused");
    std::vector<uint8_t> bad = sent[5999];
    bad[20] ^= 1;
    expect(!client.open(bad.data(), bad.size(), out), "a changed byte is refused");
    bad = sent[2];
    bad[0] = 77;
    expect(!client.open(bad.data(), bad.size(), out), "a changed sequence is refused");
    expect(client.open(sent[2].data(), sent[2].size(), out), "forgeries do not move the window");
    expect(!host.open(sent[3].data(), sent[3].size(), out), "a datagram sent back to its author is refused");
    expect(client.open(sent[5999].data(), sent[5999].size(), out) && !client.open(sent[4].data(), sent[4].size(), out), "far too old is refused");
    expect(client.open(sent[5000].data(), sent[5000].size(), out) && !client.open(sent[5000].data(), sent[5000].size(), out), "the window moved correctly");
}

// A slow link between both ends: mbps, a queue of limited size that overflows, and some delay each way.
struct SlowLink {
    SOCKET s = INVALID_SOCKET;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> overflowed{0};
    std::thread th;
    void start(uint16_t clientPort, uint16_t hostPort, double mbps, size_t queueBytes, int delayMs) {
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        int len = sizeof(a);
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        th = std::thread([=, this]() mutable {
            struct Packet { uint64_t due; std::vector<char> data; uint16_t to; };
            std::deque<Packet> down, up;
            uint64_t freeAt = 0;
            char buf[2048];
            while (!stop) {
                fd_set rf; FD_ZERO(&rf); FD_SET(s, &rf);
                timeval tv{ 0, 1000 };
                const bool got = select(0, &rf, nullptr, nullptr, &tv) > 0;
                uint64_t now = net::nowUs();
                if (got) {
                    sockaddr_in f{};
                    int fl = sizeof(f);
                    const int n = recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&f), &fl);
                    if (n > 0 && f.sin_port == htons(hostPort)) {
                        freeAt = std::max(freeAt, now);
                        if (double(freeAt - now) * mbps / 8 > double(queueBytes)) ++overflowed;
                        else {
                            freeAt += uint64_t(n * 8 / mbps);
                            down.push_back({ freeAt + uint64_t(delayMs) * 1000, { buf, buf + n }, clientPort });
                        }
                    } else if (n > 0) {
                        up.push_back({ now + uint64_t(delayMs) * 1000, { buf, buf + n }, hostPort });
                    }
                }
                now = net::nowUs();
                for (auto* q : { &down, &up }) while (!q->empty() && q->front().due <= now) {
                    a.sin_port = htons(q->front().to);
                    sendto(s, q->front().data.data(), int(q->front().data.size()), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
                    q->pop_front();
                }
            }
        });
    }
    ~SlowLink() { stop = true; if (th.joinable()) th.join(); closesocket(s); }
};

// A host and a client joined by an encrypted TCP channel and the UDP path, without capture or decoding.
struct Pair {
    SOCKET a = INVALID_SOCKET, b = INVALID_SOCKET;
    net::HandshakeKeys hk = testKeys();
    net::EncryptedChannel host, client;
    udp::Sender tx;
    udp::Receiver rx;
    udp::FrameQueue queue;
    std::thread hostRx, clientRx, video;
    std::atomic<int> active{-1}, received{0}, wrong{0}, viaTcp{0};
    std::atomic<uint64_t> worstUs{0};
    std::mutex mx;
    std::map<uint32_t, uint64_t> sentUs;
    std::vector<uint64_t> delays;
    uint32_t nextId = 0;

    explicit Pair(uint16_t port) {
        std::wstring e;
        SOCKET l = net::tcpListen(port, e);
        b = net::tcpConnect("127.0.0.1", port, 2000, e);
        a = accept(l, nullptr, nullptr);
        closesocket(l);
        net::setNoDelay(a, true); net::setNoDelay(b, true);
        host.attach(a); client.attach(b);
        host.setKeys(hk.encS2C, hk.nonceS2C, hk.encC2S, hk.nonceC2S);
        client.setKeys(hk.encC2S, hk.nonceC2S, hk.encS2C, hk.nonceS2C);
        queue.start(true);
        hostRx = std::thread([this] {
            uint16_t t; std::vector<uint8_t> p; uint32_t id;
            while (host.recvMsg(t, p)) if (net::ByteReader(p).u32(id)) tx.onAck(id);
        });
        clientRx = std::thread([this] {
            uint16_t t; std::vector<uint8_t> p;
            while (client.recvMsg(t, p)) queue.pushTcp(t, std::move(p));
        });
        video = std::thread([this] {
            udp::FrameQueue::Item it;
            uint32_t expected = 0;
            while (queue.pop(it)) {
                uint32_t id = 0;
                net::ByteReader(it.payload).u32(id);
                if (id != expected++ || it.payload != content(id)) ++wrong;
                {
                    std::lock_guard<std::mutex> lk(mx);
                    delays.push_back(net::nowUs() - sentUs[id]);
                }
                ++received;
                net::ByteWriter w; w.u32(id);
                client.sendMsg(proto::MSG_FRAME_ACK, w.vec());
            }
        });
    }
    ~Pair() {
        ::shutdown(a, SD_BOTH); ::shutdown(b, SD_BOTH);
        queue.stop();
        hostRx.join(); clientRx.join(); video.join();
        rx.close(); tx.close();
        closesocket(a); closesocket(b);
    }
    // Sizes from 5 bytes to 200 KB, with the exact fragment multiples in between.
    static std::vector<uint8_t> content(uint32_t id) {
        std::mt19937 rng(id);
        const size_t n = id % 7 == 0 ? 1200 * (1 + id % 5) : id % 50 == 1 ? 200000 : 5 + rng() % 40000;
        net::ByteWriter w;
        w.u32(id);
        while (w.size() < n) w.u8(uint8_t(rng()));
        return std::move(w.vec());
    }
    bool openUdp(SlowLink* link = nullptr) {
        udp::Sender::Hooks h;
        h.sendTcp = [this](uint16_t t, const std::vector<uint8_t>& p) { return host.sendMsg(t, p); };
        h.onState = [this](bool v) { active = v ? 1 : 0; };
        if (!tx.open(a, 0, hk, h) || !rx.open(b, hk, queue, [] { return 5; })) return false;
        if (link) link->start(rx.port(), tx.port(), 25, 64 * 1024, 2);
        tx.enable(link ? link->port : rx.port());
        rx.setServerPort(link ? link->port : tx.port());
        return true;
    }
    bool wait(const std::function<bool()>& f, int ms) {
        for (const uint64_t t0 = net::nowMs(); net::nowMs() - t0 < uint64_t(ms); Sleep(5)) if (f()) return true;
        return f();
    }
    void frames(int n, int everyMs) {
        for (int i = 0; i < n; ++i) {
            const uint32_t id = nextId++;
            const std::vector<uint8_t> p = content(id);
            { std::lock_guard<std::mutex> lk(mx); sentUs[id] = net::nowUs(); }
            const uint16_t type = id % 3 ? proto::MSG_VIDEO_H264 : proto::MSG_EXACT_TILES;
            if (!tx.send(type, id, p)) { ++viaTcp; host.sendMsg(type, p); }
            Sleep(DWORD(everyMs));
        }
    }
    bool allIn(int ms) { return wait([this] { return received.load() == int(nextId); }, ms) && wrong == 0; }
    void report(const char* name) {
        std::lock_guard<std::mutex> lk(mx);
        std::sort(delays.begin(), delays.end());
        const udp::SenderStats s = tx.stats();
        if (!delays.empty())
            printf("      %s: mediana %.1f ms, 95%% ate %.1f ms, pior %.1f ms | %llu pacotes, %llu reenviados, %llu pelo TCP\n", name,
                   double(delays[delays.size() / 2]) / 1000, double(delays[delays.size() * 95 / 100]) / 1000, double(delays.back()) / 1000,
                   (unsigned long long)s.packets, (unsigned long long)s.resent, (unsigned long long)s.viaTcp);
        delays.clear();
    }
};

// Same frames over TCP and over UDP. For use with loss imposed on the loopback from outside (iptables, clumsy).
static int compare() {
    for (bool overUdp : { false, true }) {
        Pair p(overUdp ? 47962 : 47961);
        if (overUdp && (!p.openUdp() || !p.wait([&] { return p.active == 1; }, 5000))) return 1;
        p.frames(1500, 16);
        p.wait([&] { return p.received.load() == int(p.nextId); }, 10000);
        p.report(overUdp ? "UDP" : "TCP");
    }
    return 0;
}

int main(int argc, char**) {
    net::init();
    timeBeginPeriod(1);
    if (argc > 1) return compare();
    testCipher();

    uint16_t port = 47941;
    for (int loss : { 0, 2, 10, 30 }) {
        udp::testLossPercent = loss;
        Pair p(port++);
        printf("\n--- perda de %d%%\n", loss);
        p.frames(5, 10); // starts over TCP
        expect(p.openUdp() && p.wait([&] { return p.active == 1; }, 5000), "UDP comes into use");
        p.report("inicio por TCP");
        const int before = p.viaTcp;
        p.frames(150, 16);
        expect(p.allIn(10000), "every frame arrives intact, once and in order");
        if (loss <= 10) expect(p.viaTcp == before, "all of them over UDP");
        p.report("UDP");
    }
    {
        printf("\n--- rede de 25 Mbps com fila curta\n");
        udp::testLossPercent = 0;
        SlowLink link;
        Pair p(port++);
        expect(p.openUdp(&link) && p.wait([&] { return p.active == 1; }, 5000), "UDP comes into use");
        p.frames(200, 16);
        expect(p.allIn(5000), "every frame arrives although the queue overflows");
        printf("      pacotes descartados pela fila: %d\n", link.overflowed.load());
        p.report("UDP");
    }
    {
        printf("\n--- UDP bloqueado\n");
        udp::testLossPercent = 100;
        Pair p(port++);
        p.openUdp();
        p.frames(50, 10);
        expect(p.allIn(3000), "the picture goes on over TCP");
        expect(p.wait([&] { return p.active == 0; }, 6000), "and the user is told");
    }
    {
        printf("\n--- UDP para de passar no meio da sessao, e volta\n");
        udp::testLossPercent = 0;
        Pair p(port++);
        p.openUdp();
        expect(p.wait([&] { return p.active == 1; }, 3000), "UDP in use");
        p.frames(20, 10);
        udp::testLossPercent = 100;
        p.frames(250, 12);
        expect(p.active == 0, "back to TCP by itself");
        expect(p.allIn(5000), "nothing was lost on the way");
        p.report("durante a queda do UDP");
        udp::testLossPercent = 0;
        expect(p.wait([&] { return p.active == 1; }, 8000), "UDP is used again when it works");
        p.frames(20, 10);
        p.tx.enable(0); // the user turns it off in the middle of the stream
        p.frames(20, 10);
        expect(p.active == 0 && p.allIn(3000), "turned off without losing a frame");
    }
    timeEndPeriod(1);
    net::cleanup();
    printf(gFailures ? "\n%d FALHA(S)\n" : "\nUDP OK\n", gFailures);
    return gFailures ? 1 : 0;
}
