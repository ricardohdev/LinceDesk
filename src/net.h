#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <string>
#include <atomic>
#include <mutex>
#include "protocol.h"

namespace net {

bool init();
void cleanup();
uint64_t nowMs();
uint64_t nowUs();

class ByteWriter {
public:
    void reserve(size_t n) { buf_.reserve(n); }
    void u8(uint8_t v) { buf_.push_back(v); }
    void u16(uint16_t v) { buf_.push_back(uint8_t(v)); buf_.push_back(uint8_t(v >> 8)); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) buf_.push_back(uint8_t(v >> (i * 8))); }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) buf_.push_back(uint8_t(v >> (i * 8))); }
    void i32(int32_t v) { u32(uint32_t(v)); }
    void bytes(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        buf_.insert(buf_.end(), b, b + n);
    }
    void str(const std::string& s) { u32(uint32_t(s.size())); bytes(s.data(), s.size()); }
    void blob(const std::vector<uint8_t>& v) { u32(uint32_t(v.size())); bytes(v.data(), v.size()); }
    const uint8_t* data() const { return buf_.data(); }
    size_t size() const { return buf_.size(); }
    std::vector<uint8_t>& vec() { return buf_; }

private:
    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* p, size_t n) : p_(p), end_(p + n) {}
    explicit ByteReader(const std::vector<uint8_t>& v) : p_(v.data()), end_(v.data() + v.size()) {}
    size_t remaining() const { return size_t(end_ - p_); }
    bool u8(uint8_t& v) { if (remaining() < 1) return false; v = *p_++; return true; }
    bool u16(uint16_t& v) {
        if (remaining() < 2) return false;
        v = uint16_t(p_[0]) | (uint16_t(p_[1]) << 8); p_ += 2; return true;
    }
    bool u32(uint32_t& v) {
        if (remaining() < 4) return false;
        v = uint32_t(p_[0]) | (uint32_t(p_[1]) << 8) | (uint32_t(p_[2]) << 16) | (uint32_t(p_[3]) << 24);
        p_ += 4; return true;
    }
    bool u64(uint64_t& v) {
        if (remaining() < 8) return false;
        v = 0; for (int i = 0; i < 8; ++i) v |= uint64_t(p_[i]) << (i * 8);
        p_ += 8; return true;
    }
    bool i32(int32_t& v) { uint32_t t; if (!u32(t)) return false; v = int32_t(t); return true; }
    bool bytes(void* out, size_t n) {
        if (remaining() < n) return false;
        memcpy(out, p_, n); p_ += n; return true;
    }
    bool view(const uint8_t*& out, size_t n) {
        if (remaining() < n) return false;
        out = p_; p_ += n; return true;
    }
    bool str(std::string& out, uint32_t maxLen = 4096) {
        uint32_t n;
        if (!u32(n) || n > maxLen || remaining() < n) return false;
        out.assign(reinterpret_cast<const char*>(p_), n); p_ += n; return true;
    }
    bool blob(std::vector<uint8_t>& out, uint32_t maxLen = proto::kMaxRecord) {
        uint32_t n;
        if (!u32(n) || n > maxLen || remaining() < n) return false;
        out.assign(p_, p_ + n); p_ += n; return true;
    }

private:
    const uint8_t* p_;
    const uint8_t* end_;
};

// On failure err receives the Winsock error, or 0 when the other side closed the connection.
bool sendAll(SOCKET s, const void* data, size_t len, int* err = nullptr);
bool recvAll(SOCKET s, void* data, size_t len, int* err = nullptr);
// Like recvAll, but the whole buffer must arrive before deadlineMs (nowMs clock), however slowly the peer trickles bytes.
bool recvAllUntil(SOCKET s, void* data, size_t len, uint64_t deadlineMs);
void closeSocket(SOCKET& s);
void setTimeouts(SOCKET s, DWORD recvMs, DWORD sendMs);
void setNoDelay(SOCKET s, bool on);
void enableKeepAlive(SOCKET s, DWORD timeMs = 10000, DWORD intervalMs = 2000);
std::string sockaddrIp(const sockaddr_in& a);

SOCKET tcpListen(uint16_t port, std::wstring& err);
SOCKET tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::wstring& err);
bool getLocalAddressFor(SOCKET s, std::string& out);

struct HandshakeKeys {
    uint8_t master[32];
    uint8_t clientProof[32];
    uint8_t serverProof[32];
    uint8_t encC2S[32]; // AES-256-GCM key client -> server
    uint8_t encS2C[32]; // AES-256-GCM key server -> client
    uint8_t nonceC2S[4];
    uint8_t nonceS2C[4];
    // The optional UDP path (udp.h) has keys of its own, so it can never repeat a nonce of the TCP channel.
    uint8_t udpC2S[32];
    uint8_t udpS2C[32];
    uint8_t udpNonceC2S[4];
    uint8_t udpNonceS2C[4];
};

// AES-256-GCM key handle (CNG). Release with releaseGcmKey, also after a failure.
bool initGcmKey(void*& outAlg, void*& outKey, const uint8_t key[32]);
void releaseGcmKey(void*& alg, void*& key);

void deriveHandshakeKeys(const std::string& password, const uint8_t clientNonce[32],
                         const uint8_t serverNonce[32], HandshakeKeys& out);

// Encrypted message channel using AES-256-GCM (Windows CNG/BCrypt, AES-NI accelerated).
// Record: [u32 payloadLen][u16 type][u16 flags][ciphertext payloadLen][tag 16]
// Nonce = 4-byte prefix || 8-byte LE sequence. AAD = record header (8 bytes) || 8-byte LE sequence.
class EncryptedChannel {
public:
    EncryptedChannel();
    ~EncryptedChannel();
    EncryptedChannel(const EncryptedChannel&) = delete;
    EncryptedChannel& operator=(const EncryptedChannel&) = delete;

    void attach(SOCKET s); // INVALID_SOCKET detaches: later sends fail instead of reaching a reused handle
    // Separate AES-256 keys and nonce prefixes for each direction.
    bool setKeys(const uint8_t sendKey[32], const uint8_t sendNonce[4],
                 const uint8_t recvKey[32], const uint8_t recvNonce[4]);
    // Continues an existing channel after pre-session messages were already exchanged.
    void setRecvSeq(uint64_t seq) { recvSeq_ = seq; }
    bool sendMsg(uint16_t type, const uint8_t* payload = nullptr, uint32_t len = 0);
    bool sendMsg(uint16_t type, const std::vector<uint8_t>& payload) {
        return sendMsg(type, payload.data(), uint32_t(payload.size()));
    }
    bool recvMsg(uint16_t& type, std::vector<uint8_t>& payload);
    // Why the connection failed (first failure only), for the log. Empty while it works.
    std::wstring failure() const;

private:
    void noteFailure(const wchar_t* operation, int err);
    mutable std::mutex failureMx_;
    std::wstring failure_;
    std::atomic<uint64_t> lastRecvMs_{0};
    void releaseKeys();
    SOCKET s_ = INVALID_SOCKET;
    void* hAlgSend_ = nullptr;
    void* hAlgRecv_ = nullptr;
    void* hKeySend_ = nullptr;
    void* hKeyRecv_ = nullptr;
    uint8_t sendNoncePrefix_[4] = {};
    uint8_t recvNoncePrefix_[4] = {};
    uint64_t sendSeq_ = 0;
    uint64_t recvSeq_ = 0;
    bool keysSet_ = false;
    std::mutex sendMutex_;
};

} // namespace net
