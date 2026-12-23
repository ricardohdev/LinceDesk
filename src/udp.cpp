#include "udp.h"
#include <bcrypt.h>
#include <mmsystem.h>
#include <algorithm>
#include <cstring>

namespace udp {

std::atomic<int> testLossPercent{0};

namespace {

// First byte of every datagram, inside the encryption.
enum Kind : uint8_t {
    K_DATA = 1,   // S->C : u32 frameId, u16 type, u16 fragment, u16 fragments, bytes
    K_BEACON = 2, // S->C : u32 frameId, u16 fragments; the newest frame sent, so that a lost ending is noticed
    K_HELLO = 3,  // both : u8 heard (C->S: datagrams from the server are arriving)
    K_NACK = 4,   // C->S : per frame u32 frameId, u16 n, n * u16 fragment; n = kAll without a list: the whole frame
};
constexpr uint16_t kAll = 0xFFFF;

constexpr size_t kFragment = 1200; // the datagram also fits in the MTU of common VPNs
constexpr size_t kMaxFragments = 4096;
constexpr size_t kMaxDatagram = 1500;
constexpr uint32_t kMaxNackFrames = 64;

constexpr uint64_t kDeadUs = 2000000;      // no sign from the client: back to TCP
constexpr uint64_t kGiveUpUs = 4000000;    // no answer at all: say that UDP is not available
constexpr uint64_t kTcpAfterUs = 300000;   // a frame UDP could not deliver in this time also goes over TCP
constexpr uint64_t kReorderUs = 2000;      // a late datagram is not a lost one yet
constexpr double kMinPace = 1.0, kMaxPace = 50.0; // bytes per microsecond (8 to 400 Mbps)

bool before(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }

bool dropForTest() {
    const int pct = testLossPercent.load(std::memory_order_relaxed);
    if (pct <= 0) return false;
    static std::atomic<uint32_t> state{12345};
    const uint32_t x = state.fetch_add(0x9E3779B9u);
    uint32_t h = x ^ (x >> 16);
    h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u; h ^= h >> 16;
    return int(h % 100) < pct;
}

SOCKET openSocket(SOCKET tcp, uint16_t preferredPort, uint16_t& port, sockaddr_in& peer) {
    sockaddr_in local{};
    int len = sizeof(local);
    if (getsockname(tcp, reinterpret_cast<sockaddr*>(&local), &len) != 0) return INVALID_SOCKET;
    len = sizeof(peer);
    if (getpeername(tcp, reinterpret_cast<sockaddr*>(&peer), &len) != 0) return INVALID_SOCKET;
    peer.sin_port = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    local.sin_port = htons(preferredPort);
    if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        local.sin_port = 0;
        if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) { closesocket(s); return INVALID_SOCKET; }
    }
    len = sizeof(local);
    getsockname(s, reinterpret_cast<sockaddr*>(&local), &len);
    port = ntohs(local.sin_port);
    int buf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    buf = 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    return s;
}

// Waits up to ms for a datagram. False when there is none.
bool readable(SOCKET s, int ms) {
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(s, &rf);
    timeval tv{ 0, ms * 1000 };
    return select(0, &rf, nullptr, nullptr, &tv) > 0;
}

// Next datagram from the peer's address; 0 when the socket is empty. Errors about earlier sends (ICMP) are not ours to handle.
size_t receive(SOCKET s, const sockaddr_in& peer, uint8_t* buf, uint16_t& fromPort) {
    for (int i = 0; i < 64; ++i) {
        sockaddr_in from{};
        int flen = sizeof(from);
        const int n = recvfrom(s, reinterpret_cast<char*>(buf), int(kMaxDatagram), 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return 0;
        if (n <= 0 || from.sin_addr.s_addr != peer.sin_addr.s_addr) continue;
        fromPort = ntohs(from.sin_port);
        return size_t(n);
    }
    return 0;
}

} // namespace

// ------------------------------- Cipher -------------------------------

Cipher::~Cipher() {
    net::releaseGcmKey(algSend_, keySend_);
    net::releaseGcmKey(algRecv_, keyRecv_);
}

bool Cipher::init(const uint8_t sendKey[32], const uint8_t sendNonce[4], const uint8_t recvKey[32], const uint8_t recvNonce[4]) {
    if (keySend_ || keyRecv_) return false; // starting again would repeat sequence numbers
    memcpy(sendNonce_, sendNonce, 4);
    memcpy(recvNonce_, recvNonce, 4);
    return net::initGcmKey(algSend_, keySend_, sendKey) && net::initGcmKey(algRecv_, keyRecv_, recvKey);
}

bool Cipher::seal(const uint8_t* plain, size_t len, std::vector<uint8_t>& datagram) {
    if (!keySend_ || len == 0) return false;
    const uint64_t seq = sendSeq_++;
    datagram.resize(8 + len + 16);
    for (int i = 0; i < 8; ++i) datagram[size_t(i)] = uint8_t(seq >> (i * 8));
    uint8_t nonce[12];
    memcpy(nonce, sendNonce_, 4);
    memcpy(nonce + 4, datagram.data(), 8);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = nonce; ai.cbNonce = 12;
    ai.pbAuthData = datagram.data(); ai.cbAuthData = 8;
    ai.pbTag = datagram.data() + 8 + len; ai.cbTag = 16;
    ULONG out = 0;
    return BCryptEncrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(keySend_), const_cast<PUCHAR>(plain), ULONG(len), &ai,
                         nullptr, 0, datagram.data() + 8, ULONG(len), &out, 0) == 0 && out == len;
}

bool Cipher::open(const uint8_t* datagram, size_t len, std::vector<uint8_t>& plain) {
    if (!keyRecv_ || len <= 8 + 16) return false;
    uint64_t seq = 0;
    for (int i = 0; i < 8; ++i) seq |= uint64_t(datagram[i]) << (i * 8);
    if (seq == UINT64_MAX || seq + kWindow < recvTop_) return false; // too old to tell whether it is a repeat
    const uint64_t bit = 1ull << (seq % 64);
    uint64_t& word = seen_[size_t(seq % kWindow / 64)];
    if (seq < recvTop_ && (word & bit)) return false;

    const size_t n = len - 8 - 16;
    plain.resize(n);
    uint8_t nonce[12];
    memcpy(nonce, recvNonce_, 4);
    memcpy(nonce + 4, datagram, 8);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = nonce; ai.cbNonce = 12;
    ai.pbAuthData = const_cast<PUCHAR>(datagram); ai.cbAuthData = 8;
    ai.pbTag = const_cast<PUCHAR>(datagram + 8 + n); ai.cbTag = 16;
    ULONG out = 0;
    if (BCryptDecrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(keyRecv_), const_cast<PUCHAR>(datagram + 8), ULONG(n), &ai, nullptr, 0,
                      plain.data(), ULONG(n), &out, 0) != 0 || out != n) return false;

    // Only an authentic datagram moves the window.
    if (seq >= recvTop_) {
        if (seq - recvTop_ >= kWindow) std::fill(seen_.begin(), seen_.end(), 0);
        else for (uint64_t s = recvTop_; s <= seq; ++s) seen_[size_t(s % kWindow / 64)] &= ~(1ull << (s % 64));
        recvTop_ = seq + 1;
    }
    word |= bit;
    return true;
}

// ------------------------------- Sender -------------------------------

bool Sender::open(SOCKET tcp, uint16_t preferredPort, const net::HandshakeKeys& hk, Hooks hooks) {
    if (isOpen()) return true;
    if (!cipher_.init(hk.udpS2C, hk.udpNonceS2C, hk.udpC2S, hk.udpNonceC2S)) return false;
    sock_ = openSocket(tcp, preferredPort, port_, peer_);
    if (!isOpen()) return false;
    hooks_ = std::move(hooks);
    tx_ = std::thread([this] { txLoop(); });
    rx_ = std::thread([this] { rxLoop(); });
    return true;
}

void Sender::enable(uint16_t clientPort) {
    {
        std::lock_guard<std::mutex> lk(mx_);
        enabled_ = clientPort != 0;
        if (enabled_) {
            peer_.sin_port = htons(clientPort);
            enabledUs_ = net::nowUs();
            heardUs_ = retryUs_ = helloUs_ = 0;
            told_ = false;
        }
    }
    cv_.notify_all();
}

void Sender::close() {
    {
        std::lock_guard<std::mutex> lk(mx_);
        stop_ = true;
        active_ = false;
    }
    cv_.notify_all();
    if (tx_.joinable()) tx_.join();
    if (rx_.joinable()) rx_.join();
    if (sock_ != INVALID_SOCKET) closesocket(sock_);
    sock_ = INVALID_SOCKET;
    pending_.clear();
}

SenderStats Sender::stats() const {
    std::lock_guard<std::mutex> lk(mx_);
    return stats_;
}

bool Sender::send(uint16_t type, uint32_t id, const std::vector<uint8_t>& payload) {
    const size_t count = (payload.size() + kFragment - 1) / kFragment;
    if (count == 0 || count > kMaxFragments) return false;
    auto copy = std::make_shared<const std::vector<uint8_t>>(payload);
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (!active_) return false;
        Frame f;
        f.id = id;
        f.type = type;
        f.data = std::move(copy);
        f.resentUs.assign(count, 0);
        if (pending_.empty()) ackUs_ = net::nowUs();
        pending_.push_back(std::move(f));
    }
    cv_.notify_all();
    return true;
}

void Sender::onAck(uint32_t id) {
    std::lock_guard<std::mutex> lk(mx_);
    while (!pending_.empty() && !before(id, pending_.front().id)) pending_.pop_front();
    ackUs_ = net::nowUs();
}

Sender::Frame* Sender::find(uint32_t id) {
    for (Frame& f : pending_) if (f.id == id) return &f;
    return nullptr;
}

void Sender::transmit(const net::ByteWriter& w) {
    if (!cipher_.seal(w.data(), w.size(), datagram_) || dropForTest()) return;
    // A full socket buffer is just another lost datagram.
    sendto(sock_, reinterpret_cast<const char*>(datagram_.data()), int(datagram_.size()), 0, reinterpret_cast<const sockaddr*>(&peer_), sizeof(peer_));
}

void Sender::sendFragment(Frame& f, size_t i) {
    const size_t at = i * kFragment, n = std::min(kFragment, f.data->size() - at);
    net::ByteWriter w;
    w.reserve(11 + n);
    w.u8(K_DATA); w.u32(f.id); w.u16(f.type); w.u16(uint16_t(i)); w.u16(uint16_t(f.resentUs.size()));
    w.bytes(f.data->data() + at, n);
    transmit(w);
    tokens_ -= double(w.size() + 24 + 28);
    ++windowSent_;
    ++stats_.packets;
}

bool Sender::sendOne(uint64_t now) {
    while (!again_.empty()) {
        const auto [id, i] = again_.front();
        again_.pop_front();
        Frame* f = find(id);
        if (!f) continue; // acknowledged meanwhile
        sendFragment(*f, i);
        ++stats_.resent;
        return true;
    }
    for (Frame& f : pending_) {
        if (f.next >= f.resentUs.size()) continue;
        sendFragment(f, f.next);
        if (++f.next == f.resentUs.size()) f.doneUs = now;
        beaconGapUs_ = 5000;
        beaconUs_ = now + beaconGapUs_;
        return true;
    }
    return false;
}

// Occasional loss is normal on Wi-Fi and does not slow us down; a lot of it means that some queue on the way overflows.
void Sender::adjustPace(uint64_t now) {
    if (now - paceUs_ < 100000) return;
    if (windowSent_ >= 40) {
        const double loss = double(windowLost_) / double(windowSent_);
        if (loss > 0.15) bytesPerUs_ = std::max(kMinPace, bytesPerUs_ * 0.85);
        else if (loss < 0.12) bytesPerUs_ = std::min(kMaxPace, bytesPerUs_ * 1.1);
        windowSent_ = windowLost_ = 0;
    }
    paceUs_ = now;
}

void Sender::txLoop() {
    std::unique_lock<std::mutex> lk(mx_);
    std::vector<Frame> overTcp;
    while (!stop_) {
        uint64_t now = net::nowUs();
        const bool alive = enabled_ && heardUs_ != 0 && now - heardUs_ < kDeadUs;
        bool tell = false;
        if (!active_ && alive && now >= retryUs_) {
            active_ = tell = told_ = true;
        } else if (active_ && !alive) {
            active_ = false;
            tell = told_ = true;
            retryUs_ = now + 3000000;
            for (Frame& f : pending_) if (!f.viaTcp) overTcp.push_back(std::move(f));
            pending_.clear();
            again_.clear();
        } else if (!active_ && enabled_ && !told_ && now - enabledUs_ > kGiveUpUs) {
            tell = told_ = true; // keep trying, but the user should know
        }
        // The oldest frame blocks the picture on the other side, so it does not wait for UDP forever.
        if (active_ && !pending_.empty()) {
            Frame& f = pending_.front();
            if (f.doneUs && !f.viaTcp && now - f.doneUs > kTcpAfterUs && now - ackUs_ > 50000) {
                f.viaTcp = true;
                overTcp.push_back(f);
            }
        }
        if (tell || !overTcp.empty()) {
            stats_.viaTcp += overTcp.size();
            const bool state = active_;
            lk.unlock(); // TCP may block
            for (const Frame& f : overTcp) hooks_.sendTcp(f.type, *f.data);
            overTcp.clear();
            if (tell) hooks_.onState(state);
            lk.lock();
            continue;
        }

        if (enabled_ && now >= helloUs_) {
            helloUs_ = now + (active_ ? 500000 : told_ ? 1000000 : 100000);
            net::ByteWriter w;
            w.u8(K_HELLO); w.u8(1);
            transmit(w);
        }
        adjustPace(now);
        tokens_ = std::min(tokens_ + bytesPerUs_ * double(now - tokensUs_), std::max(24000.0, bytesPerUs_ * 4000));
        tokensUs_ = now;
        bool more = true;
        while (tokens_ > 0 && (more = sendOne(now))) {}
        if (!more && !pending_.empty() && now >= beaconUs_) {
            net::ByteWriter w;
            w.u8(K_BEACON); w.u32(pending_.back().id); w.u16(uint16_t(pending_.back().resentUs.size()));
            transmit(w);
            beaconGapUs_ = std::min<uint64_t>(beaconGapUs_ * 2, 50000);
            beaconUs_ = now + beaconGapUs_;
        }
        cv_.wait_for(lk, std::chrono::milliseconds(pending_.empty() ? 20 : 1));
    }
}

void Sender::onNack(net::ByteReader& r, uint64_t now) {
    uint32_t id = 0;
    uint16_t n = 0;
    while (r.u32(id) && r.u16(n)) {
        Frame* f = find(id);
        auto resend = [&](size_t i) {
            if (!f || i >= f->next || now - f->resentUs[i] < 4000) return; // not sent yet, or on its way again
            f->resentUs[i] = now;
            again_.push_back({ id, uint16_t(i) });
            ++windowLost_;
        };
        if (n == kAll) {
            for (size_t i = 0; f && i < f->next; ++i) resend(i);
            continue;
        }
        for (uint16_t k = 0, i = 0; k < n; ++k) {
            if (!r.u16(i)) return;
            resend(i);
        }
    }
}

void Sender::rxLoop() {
    std::vector<uint8_t> buf(kMaxDatagram), plain;
    for (;;) {
        sockaddr_in peer;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (stop_) return;
            peer = peer_;
        }
        if (!readable(sock_, 100)) continue;
        uint16_t from = 0;
        size_t n = receive(sock_, peer, buf.data(), from);
        if (n == 0 || !cipher_.open(buf.data(), n, plain)) continue;
        net::ByteReader r(plain);
        uint8_t kind = 0, heard = 0;
        r.u8(kind);
        std::lock_guard<std::mutex> lk(mx_);
        const uint64_t now = net::nowUs();
        if (enabled_) peer_.sin_port = htons(from); // authentic: follow it through address translation
        if (kind == K_HELLO && r.u8(heard) && heard) {
            heardUs_ = now;
        } else if (kind == K_NACK) {
            heardUs_ = now;
            onNack(r, now);
        }
        cv_.notify_all();
    }
}

// ------------------------------- FrameQueue -------------------------------

void FrameQueue::start(bool ordered) {
    std::lock_guard<std::mutex> lk(mx_);
    ready_.clear();
    waiting_.clear();
    readyBytes_ = 0;
    next_ = 0;
    ordered_ = ordered;
    tilesOnly_ = stop_ = false;
}

void FrameQueue::stop() {
    {
        std::lock_guard<std::mutex> lk(mx_);
        stop_ = true;
    }
    cv_.notify_all();
}

uint32_t FrameQueue::next() const {
    std::lock_guard<std::mutex> lk(mx_);
    return next_;
}

bool FrameQueue::wantedLocked(uint32_t id) const {
    return ordered_ && !tilesOnly_ && !before(id, next_) && id - next_ < kMaxAhead && !waiting_.count(id);
}

bool FrameQueue::wanted(uint32_t id) const {
    std::lock_guard<std::mutex> lk(mx_);
    return wantedLocked(id);
}

void FrameQueue::place(uint16_t type, std::vector<uint8_t>&& payload) {
    auto ready = [&](Item&& it) {
        readyBytes_ += it.payload.size();
        ready_.push_back(std::move(it));
    };
    if (type == proto::MSG_VIDEO_FRAME) {
        // The host gave up on video for good: its tiles have ids of their own and start from a full picture.
        tilesOnly_ = true;
        waiting_.clear();
        ready({ type, std::move(payload) });
    } else if (!ordered_) {
        ready({ type, std::move(payload) });
    } else {
        uint32_t id = 0;
        if (!net::ByteReader(payload).u32(id)) { ready({ type, std::move(payload) }); return; } // malformed: let the decoder refuse it
        if (!wantedLocked(id)) return; // the other path was faster
        waiting_.emplace(id, Item{ type, std::move(payload) });
        for (auto it = waiting_.find(next_); it != waiting_.end(); it = waiting_.find(next_)) {
            ready(std::move(it->second));
            waiting_.erase(it);
            ++next_;
            gapSinceMs_ = net::nowMs();
        }
        if (waiting_.size() == 1 && id != next_ - 1) gapSinceMs_ = net::nowMs();
    }
}

void FrameQueue::pushTcp(uint16_t type, std::vector<uint8_t>&& payload) {
    std::unique_lock<std::mutex> lk(mx_);
    cv_.wait(lk, [&] { return stop_ || ready_.empty() || readyBytes_ + payload.size() <= kMaxReady; });
    if (stop_) return;
    place(type, std::move(payload));
    cv_.notify_all();
}

void FrameQueue::pushUdp(uint16_t type, std::vector<uint8_t>&& payload) {
    std::lock_guard<std::mutex> lk(mx_);
    if (stop_) return;
    place(type, std::move(payload));
    cv_.notify_all();
}

bool FrameQueue::pop(Item& out) {
    std::unique_lock<std::mutex> lk(mx_);
    while (!stop_ && ready_.empty()) {
        cv_.wait_for(lk, std::chrono::milliseconds(500));
        if (ready_.empty() && !waiting_.empty() && net::nowMs() - gapSinceMs_ > 12000) return false;
    }
    if (stop_) return false;
    out = std::move(ready_.front());
    ready_.pop_front();
    readyBytes_ -= out.payload.size();
    cv_.notify_all();
    return true;
}

// ------------------------------- Receiver -------------------------------

bool Receiver::open(SOCKET tcp, const net::HandshakeKeys& hk, FrameQueue& queue, std::function<int()> latencyMs) {
    if (isOpen()) return true;
    if (!cipher_.init(hk.udpC2S, hk.udpNonceC2S, hk.udpS2C, hk.udpNonceS2C)) return false;
    sock_ = openSocket(tcp, 0, port_, server_);
    if (!isOpen()) return false;
    queue_ = &queue;
    latencyMs_ = std::move(latencyMs);
    thread_ = std::thread([this] { loop(); });
    return true;
}

void Receiver::close() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (sock_ != INVALID_SOCKET) closesocket(sock_);
    sock_ = INVALID_SOCKET;
}

void Receiver::transmit(const net::ByteWriter& w) {
    if (!cipher_.seal(w.data(), w.size(), datagram_) || dropForTest()) return;
    server_.sin_port = htons(serverPort_.load());
    sendto(sock_, reinterpret_cast<const char*>(datagram_.data()), int(datagram_.size()), 0, reinterpret_cast<const sockaddr*>(&server_), sizeof(server_));
}

void Receiver::noteSent(uint32_t id) {
    if (haveTop_ && !before(top_, id)) return;
    top_ = id;
    haveTop_ = true;
}

void Receiver::onDatagram(const std::vector<uint8_t>& plain) {
    net::ByteReader r(plain);
    uint8_t kind = 0;
    uint32_t id = 0;
    uint16_t type = 0, i = 0, count = 0;
    r.u8(kind);
    if (kind != K_DATA && kind != K_BEACON) return;
    if (!r.u32(id) || (kind == K_DATA && (!r.u16(type) || !r.u16(i))) || !r.u16(count) || count == 0 || count > kMaxFragments) return;
    if (!queue_->wanted(id)) return;
    noteSent(id);
    Partial& p = partial_[id];
    if (p.count == 0) {
        p.count = count;
        p.data.resize(count * kFragment);
        p.got.assign(count, 0);
        p.askUs.assign(count, 0);
    }
    if (count != p.count) return;
    if (kind == K_BEACON) { p.through = p.count; return; }
    const size_t n = r.remaining();
    const uint8_t* bytes = nullptr;
    if (i >= count || p.got[i] || n == 0 || n > kFragment || (i + 1 < count && n != kFragment) || !r.view(bytes, n)) return;
    if (type != proto::MSG_VIDEO_H264 && type != proto::MSG_EXACT_TILES) return;
    memcpy(p.data.data() + size_t(i) * kFragment, bytes, n);
    p.got[i] = 1;
    p.type = type;
    if (i + 1 == count) p.lastSize = n;
    p.through = std::max<size_t>(p.through, i);
    if (++p.have < p.count) return;
    p.data.resize((p.count - 1) * kFragment + p.lastSize);
    const uint16_t t = p.type;
    std::vector<uint8_t> whole = std::move(p.data);
    partial_.erase(id);
    queue_->pushUdp(t, std::move(whole));
}

bool Receiver::requestMissing(uint64_t now) {
    if (!haveTop_) return false;
    const uint32_t first = queue_->next();
    while (!partial_.empty() && before(partial_.begin()->first, first)) partial_.erase(partial_.begin());
    if (before(top_, first)) return false;
    const int lat = latencyMs_();
    const uint64_t againUs = lat < 0 ? 20000 : uint64_t(std::clamp(lat * 3 / 2, 12, 120)) * 1000;
    auto due = [&](uint64_t& t) {
        if (t == 0) { t = now + kReorderUs; return false; }
        if (now < t) return false;
        t = now + againUs;
        return true;
    };
    bool missing = false;
    net::ByteWriter w;
    w.u8(K_NACK);
    const uint32_t frames = std::min(top_ - first + 1, kMaxNackFrames);
    for (uint32_t k = 0; k < frames && w.size() < kFragment - 16; ++k) {
        const uint32_t id = first + k;
        if (!queue_->wanted(id)) { partial_.erase(id); continue; } // it came over TCP
        Partial& p = partial_[id];
        if (p.count == 0) {
            missing = true;
            if (due(p.askAllUs)) { w.u32(id); w.u16(kAll); }
            continue;
        }
        const size_t through = id == top_ ? p.through : p.count;
        const size_t head = w.size();
        uint16_t n = 0;
        w.u32(id); w.u16(0);
        for (size_t i = 0; i < through && w.size() < kFragment; ++i) {
            if (p.got[i]) continue;
            missing = true;
            if (due(p.askUs[i])) { w.u16(uint16_t(i)); ++n; }
        }
        if (n == 0) { w.vec().resize(head); continue; }
        w.vec()[head + 4] = uint8_t(n);
        w.vec()[head + 5] = uint8_t(n >> 8);
    }
    if (w.size() > 1) transmit(w);
    return missing;
}

void Receiver::loop() {
    timeBeginPeriod(1); // lost datagrams are asked for within milliseconds
    std::vector<uint8_t> buf(kMaxDatagram), plain;
    uint64_t helloUs = 0;
    bool missing = false;
    while (!stop_) {
        if (readable(sock_, missing ? 2 : 20)) {
            uint16_t from = 0;
            for (int i = 0; i < 128; ++i) {
                const size_t n = receive(sock_, server_, buf.data(), from);
                if (n == 0) break;
                if (!cipher_.open(buf.data(), n, plain)) continue;
                if (heardUs_ == 0) helloUs = 0; // answer the first one at once
                heardUs_ = net::nowUs();
                onDatagram(plain);
            }
        }
        const uint64_t now = net::nowUs();
        const bool on = serverPort_.load() != 0;
        missing = on && requestMissing(now);
        if (on && now >= helloUs) {
            const bool heard = heardUs_ != 0 && now - heardUs_ < 1500000;
            helloUs = now + (heard ? 400000 : 100000);
            net::ByteWriter w;
            w.u8(K_HELLO); w.u8(heard ? 1 : 0);
            transmit(w);
        }
    }
    timeEndPeriod(1);
}

} // namespace udp
