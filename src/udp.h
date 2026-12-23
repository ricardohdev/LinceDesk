#pragma once
#include "net.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Optional UDP path for picture messages (MSG_VIDEO_H264 and MSG_EXACT_TILES). Over TCP one lost packet holds back
// everything behind it; here only the missing piece is sent again. Nothing is ever skipped: a message that UDP does not
// deliver in time also goes over TCP, and the client puts both paths back in order by frame id. Input, files and
// control messages always use TCP, which also decides when the session is over.
namespace udp {

// Tests only: percentage of datagrams thrown away instead of sent, on both sides. 100 = blocked network.
extern std::atomic<int> testLossPercent;

// Seals and opens datagrams: [u64 sequence][ciphertext][tag 16], AES-256-GCM with keys used for nothing else.
// The sequence never repeats while the keys live, and a datagram is accepted only once. One thread per direction.
class Cipher {
public:
    Cipher() = default;
    ~Cipher();
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;
    bool init(const uint8_t sendKey[32], const uint8_t sendNonce[4], const uint8_t recvKey[32], const uint8_t recvNonce[4]);
    bool seal(const uint8_t* plain, size_t len, std::vector<uint8_t>& datagram);
    bool open(const uint8_t* datagram, size_t len, std::vector<uint8_t>& plain);

private:
    static constexpr uint64_t kWindow = 4096; // datagrams that may arrive out of order
    void *algSend_ = nullptr, *algRecv_ = nullptr, *keySend_ = nullptr, *keyRecv_ = nullptr;
    uint8_t sendNonce_[4] = {}, recvNonce_[4] = {};
    uint64_t sendSeq_ = 0;
    uint64_t recvTop_ = 0; // highest accepted sequence + 1
    std::vector<uint64_t> seen_ = std::vector<uint64_t>(kWindow / 64, 0);
};

struct SenderStats {
    uint64_t packets = 0, resent = 0, viaTcp = 0;
};

// Host side. Datagrams leave at a controlled pace and stay available until the client acknowledges the frame.
class Sender {
public:
    struct Hooks {
        std::function<bool(uint16_t type, const std::vector<uint8_t>& payload)> sendTcp;
        std::function<void(bool active)> onState; // true: UDP works and is in use; false: TCP is in use
    };
    ~Sender() { close(); }

    // Binds to the address the TCP connection uses, on the same port number when it is free.
    bool open(SOCKET tcp, uint16_t preferredPort, const net::HandshakeKeys& hk, Hooks hooks);
    bool isOpen() const { return sock_ != INVALID_SOCKET; }
    uint16_t port() const { return port_; }
    void enable(uint16_t clientPort); // 0 turns UDP off
    void close();

    // Takes the frame, or returns false when it must go over TCP. Ids grow by one per frame, whatever the path.
    bool send(uint16_t type, uint32_t id, const std::vector<uint8_t>& payload);
    void onAck(uint32_t id); // the client has this frame and all before it
    SenderStats stats() const;

private:
    struct Frame {
        uint32_t id = 0;
        uint16_t type = 0;
        std::shared_ptr<const std::vector<uint8_t>> data;
        std::vector<uint64_t> resentUs; // one per fragment, 0 = never sent again
        size_t next = 0;              // first fragment not sent yet
        uint64_t doneUs = 0;          // when the last fragment left
        bool viaTcp = false;
    };
    void txLoop();
    void rxLoop();
    void onNack(net::ByteReader& r, uint64_t now);
    bool sendOne(uint64_t now); // under mx_
    void sendFragment(Frame& f, size_t i);
    void transmit(const net::ByteWriter& w);
    Frame* find(uint32_t id);
    void adjustPace(uint64_t now);

    SOCKET sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    Hooks hooks_;
    Cipher cipher_;
    std::thread tx_, rx_;
    mutable std::mutex mx_;
    std::condition_variable cv_;
    bool stop_ = false, enabled_ = false, active_ = false, told_ = false;
    sockaddr_in peer_{};
    std::deque<Frame> pending_;
    std::deque<std::pair<uint32_t, uint16_t>> again_; // fragments to send again
    uint64_t heardUs_ = 0;   // last time the client said that our datagrams reach it
    uint64_t enabledUs_ = 0, retryUs_ = 0, helloUs_ = 0, ackUs_ = 0;
    uint64_t beaconUs_ = 0, beaconGapUs_ = 0;
    double bytesPerUs_ = 10.0; // 80 Mbps to start with
    double tokens_ = 0;
    uint64_t tokensUs_ = 0, paceUs_ = 0;
    uint32_t windowSent_ = 0, windowLost_ = 0;
    SenderStats stats_;
    std::vector<uint8_t> datagram_; // tx thread
};

// Client side: puts picture messages back in order and hands them to the video thread.
class FrameQueue {
public:
    struct Item { uint16_t type = 0; std::vector<uint8_t> payload; };

    // ordered: the payload starts with a frame id and nothing is missing, so wait for gaps to be filled.
    void start(bool ordered);
    void stop();
    void pushTcp(uint16_t type, std::vector<uint8_t>&& payload); // waits while the video thread is far behind
    void pushUdp(uint16_t type, std::vector<uint8_t>&& payload);
    // Waits for the next message. False after stop(), or when a gap was never filled.
    bool pop(Item& out);
    uint32_t next() const;
    bool wanted(uint32_t id) const; // not received by any path yet

private:
    static constexpr size_t kMaxReady = 2u * 1024u * 1024u;
    static constexpr uint32_t kMaxAhead = 1024;
    void place(uint16_t type, std::vector<uint8_t>&& payload); // under mx_
    bool wantedLocked(uint32_t id) const;
    mutable std::mutex mx_;
    std::condition_variable cv_;
    std::deque<Item> ready_;
    size_t readyBytes_ = 0;
    std::map<uint32_t, Item> waiting_; // arrived before an older one
    uint64_t gapSinceMs_ = 0;
    uint32_t next_ = 0;
    bool ordered_ = false, tilesOnly_ = false, stop_ = true;
};

// Client side of the UDP path: joins fragments and asks again for the missing ones.
class Receiver {
public:
    ~Receiver() { close(); }
    bool open(SOCKET tcp, const net::HandshakeKeys& hk, FrameQueue& queue, std::function<int()> latencyMs);
    bool isOpen() const { return sock_ != INVALID_SOCKET; }
    uint16_t port() const { return port_; }
    void setServerPort(uint16_t port) { serverPort_ = port; } // 0: silent
    void close();

private:
    struct Partial {
        uint16_t type = 0;
        size_t count = 0; // fragments, 0 while no fragment arrived
        size_t have = 0, through = 0; // fragments before through were sent for sure
        std::vector<uint8_t> data;
        std::vector<uint8_t> got;
        std::vector<uint64_t> askUs; // when to ask for each missing one (again)
        uint64_t askAllUs = 0;
        size_t lastSize = 0;
    };
    void loop();
    void onDatagram(const std::vector<uint8_t>& plain);
    void noteSent(uint32_t id);
    bool requestMissing(uint64_t now); // true while something is missing
    void transmit(const net::ByteWriter& w);

    SOCKET sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<uint16_t> serverPort_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
    FrameQueue* queue_ = nullptr;
    std::function<int()> latencyMs_;
    Cipher cipher_;
    sockaddr_in server_{};
    // Receive thread only.
    std::map<uint32_t, Partial> partial_;
    uint32_t top_ = 0; // newest frame known to have been sent
    bool haveTop_ = false;
    uint64_t heardUs_ = 0;
    std::vector<uint8_t> datagram_;
};

} // namespace udp
