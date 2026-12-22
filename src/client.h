#pragma once
#include "net.h"
#include "events.h"
#include "filelane.h"
#include "wifi.h"
#include "udp.h"
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <deque>
#include <unordered_map>
#include <functional>
#include <string>
#include <vector>
#include <memory>

namespace h264 { class Decoder; }

struct ClientTarget {
    std::wstring label;
    RECT rect{};
    int monitorIndex = 0;
};

struct ClientSessionInfo {
    std::wstring hostName;
    std::vector<ClientTarget> targets;
    int currentTarget = 0;
    int fps = 30;
    uint32_t flags = 0;
    int tileSize = 64;
};

struct ClientCursor {
    uint8_t kind = 0; // proto::CursorKind
    uint16_t systemId = 0;
    int w = 0, h = 0, hotX = 0, hotY = 0;
    std::vector<uint8_t> bgra;
};

struct ClientCallbacks {
    std::function<void()> onFrame;
    std::function<void(const std::wstring&)> onClipboard;
    std::function<void(const std::wstring&)> onClosed;
    std::function<void(const ClientTransferEvent&)> onTransfer;
    std::function<void(const std::wstring&)> onNotice;
    std::function<void(const ClientSessionInfo&)> onSessionInfo; // host monitors changed
    std::function<void(const ClientCursor&)> onCursor;
    std::function<void(bool)> onUdp; // answer to setUdp and later changes: true = picture over UDP, false = over TCP
};

// Immutable picture shared with the receive thread. serial is unique within the process.
struct VideoFrame {
    std::shared_ptr<const std::vector<uint8_t>> data;
    int w = 0, h = 0, target = 0;
    bool nv12 = false; // otherwise BGRA
    uint64_t serial = 0;
};

class ClientSession {
public:
    ClientSession();
    ~ClientSession();
    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    // Blocking connect + handshake. Does not start the receiver thread.
    bool connectTo(const std::string& host, uint16_t port, const std::string& password,
                   ClientSessionInfo& infoOut, std::wstring& err, int timeoutMs = 5000);

    void start(ClientCallbacks callbacks);
    void close();
    bool isAlive() const { return alive_.load(); }

    // After onClosed: true when the link dropped, false when the other side ended the session on purpose.
    bool connectionLost() const { return !peerClosed_.load(); }
    std::wstring lossDetail() const { return channel_.failure(); } // technical cause, for the log
    // After a failed connectTo: true when trying again may work (network, busy), false for wrong password, refusal...
    bool canRetry() const { return !fatal_; }
    // After a failed connectTo: another session holds the host. With canRetry() it may be a lost one of this same computer.
    bool hostBusy() const { return busy_; }
    const std::string& host() const { return host_; }
    uint16_t port() const { return port_; }
    const std::string& password() const { return password_; }

    // Outgoing controls (thread-safe).
    void requestTarget(int idx);
    void requestFps(int fps); // needs SF_SET_FPS
    void setUdp(bool on); // picture over UDP when the network lets it through; needs SF_UDP
    void sendMouse(uint8_t action, uint8_t button, int32_t data, uint16_t nx, uint16_t ny);
    void sendKey(uint16_t vk, uint16_t scan, uint32_t flags);
    void sendClipboardUtf8(const std::string& text);
    void sendSas();
    bool sendFile(const std::wstring& path, std::wstring& err);

    // Frame access: the receiver publishes an immutable snapshot; the UI never blocks the receive thread.
    // Latest picture as BGRA. snapshotVideo returns it as received, which may be NV12 after setNv12Output(true).
    bool snapshotVideo(VideoFrame& f);
    void setNv12Output(bool v) { nv12Out_ = v; }
    bool snapshotFrame(std::shared_ptr<const std::vector<uint8_t>>& data, int& w, int& h, int& target);
    bool frameSize(int& w, int& h);
    int currentTarget();
    double fps() const { return fps_.load(); }
    double mbps() const { return mbps_.load(); }
    int latencyMs() const { return latencyMs_.load(); }

private:
    void rxLoop();
    void videoLoop();
    void updateStats();
    static bool parseSessionInfo(const std::vector<uint8_t>& payload, ClientSessionInfo& info);
    void senderLoop();
    void handleMessage(uint16_t type, std::vector<uint8_t>& payload, bool& keepGoing);
    bool applyFrame(std::vector<uint8_t>& payload);
    bool applyH264(std::vector<uint8_t>& payload);
    bool applyExact(std::vector<uint8_t>& payload);
    bool readTiles(net::ByteReader& r, int count, int w, int h, uint8_t* dst);
    void ackFrame(uint32_t frameId);
    bool prepareCanvas(int w, int h);
    void publishFrame(std::shared_ptr<std::vector<uint8_t>> frame, int target, bool nv12);
    std::shared_ptr<std::vector<uint8_t>> freeFrame(size_t bytes);
    void handleFileMessage(uint16_t type, std::vector<uint8_t>& payload);
    void writeFileMessage(uint16_t type, std::vector<uint8_t>& payload);
    void requestKeyframe();
    std::wstring closeReason_; // video thread; read after it ended
    std::wstring endReason_;   // receive thread
    void sendPingIfDue(bool force = false);
    void sendTransferEvent(const ClientTransferEvent& ev);
    void cleanupIncoming();
    void finishFromRx(const std::wstring& reason, bool callClosed);

    SOCKET sock_ = INVALID_SOCKET;
    net::EncryptedChannel channel_;
    ClientSessionInfo info_; // receive thread after start()
    std::atomic<int> targetCount_{0};
    ClientCallbacks cb_;
    std::atomic<bool> alive_{false};
    std::atomic<bool> closing_{false};
    std::atomic<bool> senderStop_{false};
    std::thread rxThread_;
    std::thread videoThread_; // decodes; owns everything marked "video thread"
    udp::FrameQueue frames_;
    udp::Receiver udp_;
    std::mutex udpMx_; // opening
    net::HandshakeKeys hk_{};
    std::atomic<int> tileSize_{64};
    std::thread sendThread_;
    std::mutex cbMx_;

    std::string host_, password_;
    uint16_t port_ = 0;
    bool fatal_ = false;
    bool busy_ = false;
    std::atomic<bool> peerClosed_{false};
    FileLane fileLane_;
    FileWindow window_;

    // presentFrame_ is an immutable snapshot swapped under frameMx_; buffers are recycled once nobody holds them.
    // rxFrame_ accumulates tiles (LZ4 mode only) and belongs to the video thread, like framePool_.
    std::vector<std::shared_ptr<std::vector<uint8_t>>> framePool_;
    std::mutex frameMx_;
    std::shared_ptr<std::vector<uint8_t>> rxFrame_;
    std::shared_ptr<std::vector<uint8_t>> presentFrame_;
    bool presentNv12_ = false;
    // BGRA picture that exact tiles are drawn on (video thread). Out of date while plain video frames arrive.
    std::vector<uint8_t> canvas_;
    bool canvasCurrent_ = false;
    uint64_t presentSerial_ = 0;
    std::atomic<bool> nv12Out_{false};
    int rxW_ = 0, rxH_ = 0; // video thread
    int fw_ = 0, fh_ = 0;
    int presentTarget_ = 0;
    std::vector<uint8_t> tileBuf_;
    WifiStreaming wifi_;
    std::unique_ptr<h264::Decoder> decoder_; // video thread
    bool decoderNeedsKey_ = true;
    bool keyRequested_ = false;
    std::atomic<int> frameTarget_{0};

    // Stats.
    std::atomic<double> fps_{0.0};
    std::atomic<double> mbps_{0.0};
    std::atomic<int> latencyMs_{-1};
    uint64_t lastPingMs_ = 0;
    std::mutex statMx_;
    uint64_t statWindowMs_ = 0;
    std::atomic<uint32_t> statFrames_{0};
    std::atomic<uint64_t> statBytes_{0};

    // Files.
    struct Incoming {
        uint32_t id = 0;
        std::wstring name, finalPath, partPath;
        uint64_t size = 0, received = 0;
        HANDLE file = INVALID_HANDLE_VALUE;
        bool error = false;
        uint64_t lastNotify = 0;
    };
    std::unordered_map<uint32_t, Incoming> incoming_;
    struct OutJob {
        uint32_t id = 0;
        std::wstring path, name;
        uint64_t size = 0;
        std::atomic<int> accept{0}; // 0 pending, 1 accepted, 2 rejected
    };
    std::mutex outMx_;
    std::condition_variable outCv_;
    std::deque<std::shared_ptr<OutJob>> outQueue_;
    std::atomic<uint32_t> nextFileId_{1};
    void handleAccept(uint32_t id, uint8_t status);
};
