#include "net.h"
#include "crypto.h"
#include <bcrypt.h>
#include <mstcpip.h>
#include <cstring>
#include <cstdio>
#include <chrono>

namespace net {

bool init() {
    WSADATA wsa{};
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

void cleanup() {
    WSACleanup();
}

uint64_t nowMs() {
    return GetTickCount64();
}

uint64_t nowUs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return uint64_t((long double)c.QuadPart * 1000000.0L / (long double)freq.QuadPart);
}

bool sendAll(SOCKET s, const void* data, size_t len, int* err) {
    const char* p = static_cast<const char*>(data);
    while (len > 0) {
        int n = send(s, p, int(len > 0x40000000 ? 0x40000000 : len), 0);
        if (n <= 0) {
            if (err) *err = WSAGetLastError();
            return false;
        }
        p += n;
        len -= size_t(n);
    }
    return true;
}

bool recvAll(SOCKET s, void* data, size_t len, int* err) {
    char* p = static_cast<char*>(data);
    while (len > 0) {
        int n = recv(s, p, int(len > 0x40000000 ? 0x40000000 : len), 0);
        if (n <= 0) {
            if (err) *err = n == 0 ? 0 : WSAGetLastError();
            return false;
        }
        p += n;
        len -= size_t(n);
    }
    return true;
}

bool recvAllUntil(SOCKET s, void* data, size_t len, uint64_t deadlineMs) {
    char* p = static_cast<char*>(data);
    while (len > 0) {
        const uint64_t now = nowMs();
        if (now >= deadlineMs) return false;
        const DWORD left = DWORD(deadlineMs - now);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&left), sizeof(left));
        int n = recv(s, p, int(len > 0x40000000 ? 0x40000000 : len), 0);
        if (n <= 0) return false;
        p += n;
        len -= size_t(n);
    }
    return true;
}

void closeSocket(SOCKET& s) {
    if (s != INVALID_SOCKET) {
        ::shutdown(s, SD_BOTH);
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

void setTimeouts(SOCKET s, DWORD recvMs, DWORD sendMs) {
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvMs), sizeof(recvMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendMs), sizeof(sendMs));
}

void setNoDelay(SOCKET s, bool on) {
    BOOL v = on ? TRUE : FALSE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&v), sizeof(v));
}

void enableKeepAlive(SOCKET s, DWORD timeMs, DWORD intervalMs) {
    BOOL on = TRUE;
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&on), sizeof(on));
    struct tcp_keepalive ka{};
    ka.onoff = 1;
    ka.keepalivetime = timeMs;
    ka.keepaliveinterval = intervalMs;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytes, nullptr, nullptr);
}

std::string sockaddrIp(const sockaddr_in& a) {
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a.sin_addr, buf, sizeof(buf));
    return std::string(buf);
}

SOCKET tcpListen(uint16_t port, std::wstring& err) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { err = L"Não foi possível criar o socket."; return INVALID_SOCKET; }
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e == WSAEADDRINUSE) err = L"A porta já está em uso por outro programa.";
        else if (e == WSAEACCES) err = L"Sem permissão para usar esta porta.";
        else err = L"Falha ao abrir a porta (código " + std::to_wstring(e) + L").";
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        err = L"Falha ao colocar o servidor em escuta (código " + std::to_wstring(e) + L").";
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

SOCKET tcpConnect(const std::string& host, uint16_t port, int timeoutMs, std::wstring& err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    int gai = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        err = L"Endereço IP inválido.";
        return INVALID_SOCKET;
    }
    SOCKET result = INVALID_SOCKET;
    int lastErr = 0;
    bool timedOut = false;
    for (addrinfo* ai = res; ai && result == INVALID_SOCKET; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) { lastErr = WSAGetLastError(); continue; }
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int rc = connect(s, ai->ai_addr, int(ai->ai_addrlen));
        if (rc == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) {
                fd_set wf, ef;
                FD_ZERO(&wf); FD_ZERO(&ef);
                FD_SET(s, &wf); FD_SET(s, &ef);
                timeval tv{};
                tv.tv_sec = timeoutMs / 1000;
                tv.tv_usec = (timeoutMs % 1000) * 1000;
                int sel = select(0, nullptr, &wf, &ef, &tv);
                if (sel > 0 && FD_ISSET(s, &wf)) {
                    int soerr = 0;
                    int slen = sizeof(soerr);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soerr), &slen);
                    if (soerr == 0) rc = 0;
                    else lastErr = soerr;
                } else if (sel == 0) {
                    timedOut = true;
                } else {
                    lastErr = WSAGetLastError();
                }
            } else {
                lastErr = e;
            }
        }
        if (rc == 0) {
            nb = 0;
            ioctlsocket(s, FIONBIO, &nb);
            result = s;
        } else {
            closesocket(s);
        }
    }
    freeaddrinfo(res);
    if (result == INVALID_SOCKET) {
        if (timedOut) err = L"Tempo esgotado ao conectar. Verifique o IP e se o servidor está ativo.";
        else if (lastErr == WSAECONNREFUSED) err = L"Conexão recusada. O servidor não está ativo nesse IP/porta.";
        else if (lastErr == WSAEHOSTUNREACH || lastErr == WSAENETUNREACH) err = L"Computador inalcançável. Verifique se estão na mesma rede.";
        else err = L"Não foi possível conectar (código " + std::to_wstring(lastErr) + L").";
    }
    return result;
}

bool getLocalAddressFor(SOCKET s, std::string& out) {
    sockaddr_in addr{};
    int len = sizeof(addr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return false;
    out = sockaddrIp(addr);
    return true;
}

static void hmacWithLabels(const uint8_t master[32], const char* label,
                           const uint8_t cnonce[32], const uint8_t snonce[32], uint8_t out[32]) {
    crypto::HmacSha256 h;
    h.init(master, 32);
    h.update(label, strlen(label));
    h.update(cnonce, 32);
    h.update(snonce, 32);
    h.final(out);
}

void deriveHandshakeKeys(const std::string& password, const uint8_t clientNonce[32],
                         const uint8_t serverNonce[32], HandshakeKeys& out) {
    uint8_t salt[12 + 64];
    memcpy(salt, "LinceDesk/v2", 12);
    memcpy(salt + 12, clientNonce, 32);
    memcpy(salt + 44, serverNonce, 32);
    crypto::pbkdf2HmacSha256(password.data(), password.size(), salt, sizeof(salt),
                             proto::kPbkdf2Iterations, out.master, 32);
    hmacWithLabels(out.master, "client-proof", clientNonce, serverNonce, out.clientProof);
    hmacWithLabels(out.master, "server-proof", clientNonce, serverNonce, out.serverProof);
    hmacWithLabels(out.master, "c2s-key", clientNonce, serverNonce, out.encC2S);
    hmacWithLabels(out.master, "s2c-key", clientNonce, serverNonce, out.encS2C);
    uint8_t tmp[32];
    hmacWithLabels(out.master, "c2s-nonce", clientNonce, serverNonce, tmp);
    memcpy(out.nonceC2S, tmp, 4);
    hmacWithLabels(out.master, "s2c-nonce", clientNonce, serverNonce, tmp);
    memcpy(out.nonceS2C, tmp, 4);
    hmacWithLabels(out.master, "udp-c2s-key", clientNonce, serverNonce, out.udpC2S);
    hmacWithLabels(out.master, "udp-s2c-key", clientNonce, serverNonce, out.udpS2C);
    hmacWithLabels(out.master, "udp-c2s-nonce", clientNonce, serverNonce, tmp);
    memcpy(out.udpNonceC2S, tmp, 4);
    hmacWithLabels(out.master, "udp-s2c-nonce", clientNonce, serverNonce, tmp);
    memcpy(out.udpNonceS2C, tmp, 4);
}

bool initGcmKey(void*& outAlg, void*& outKey, const uint8_t key[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE k = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                          sizeof(BCRYPT_CHAIN_MODE_GCM), 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    if (BCryptGenerateSymmetricKey(alg, &k, nullptr, 0, const_cast<PUCHAR>(key), 32, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    outAlg = alg;
    outKey = k;
    return true;
}

void releaseGcmKey(void*& alg, void*& key) {
    if (key) BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(key));
    if (alg) BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(alg), 0);
    alg = key = nullptr;
}

EncryptedChannel::EncryptedChannel() = default;

EncryptedChannel::~EncryptedChannel() {
    releaseKeys();
}

void EncryptedChannel::releaseKeys() {
    keysSet_ = false;
    releaseGcmKey(hAlgSend_, hKeySend_);
    releaseGcmKey(hAlgRecv_, hKeyRecv_);
}

void EncryptedChannel::attach(SOCKET s) {
    std::lock_guard<std::mutex> lock(sendMutex_);
    s_ = s;
    lastRecvMs_ = nowMs();
}

void EncryptedChannel::noteFailure(const wchar_t* operation, int err) {
    const uint64_t silentMs = nowMs() - lastRecvMs_.load();
    std::wstring what;
    if (err == 0) what = L"o outro lado fechou a conexão";
    else if (err == WSAETIMEDOUT) what = L"tempo esgotado";
    else if (err == WSAECONNRESET) what = L"conexão interrompida pelo outro lado ou pela rede";
    else if (err == WSAECONNABORTED) what = L"conexão abandonada pelo Windows por falta de resposta";
    else if (err == WSAENETDOWN || err == WSAENETUNREACH || err == WSAENETRESET || err == WSAEHOSTUNREACH) what = L"rede indisponível";
    else what = L"falha de rede";
    std::lock_guard<std::mutex> lk(failureMx_);
    if (!failure_.empty()) return;
    failure_ = std::wstring(operation) + L": " + what + (err ? L" (erro " + std::to_wstring(err) + L")" : L"") +
               L"; última mensagem recebida há " + std::to_wstring(silentMs) + L" ms";
}

std::wstring EncryptedChannel::failure() const {
    std::lock_guard<std::mutex> lk(failureMx_);
    return failure_;
}

bool EncryptedChannel::setKeys(const uint8_t sendKey[32], const uint8_t sendNonce[4],
                               const uint8_t recvKey[32], const uint8_t recvNonce[4]) {
    releaseKeys();
    memcpy(sendNoncePrefix_, sendNonce, 4);
    memcpy(recvNoncePrefix_, recvNonce, 4);
    sendSeq_ = 0;
    recvSeq_ = 0;
    if (!initGcmKey(hAlgSend_, hKeySend_, sendKey)) { releaseKeys(); return false; }
    if (!initGcmKey(hAlgRecv_, hKeyRecv_, recvKey)) { releaseKeys(); return false; }
    keysSet_ = true;
    return true;
}

bool EncryptedChannel::sendMsg(uint16_t type, const uint8_t* payload, uint32_t len) {
    if (len > proto::kMaxRecord) return false;
    std::lock_guard<std::mutex> lock(sendMutex_);
    if (!keysSet_ || s_ == INVALID_SOCKET) return false;
    const uint64_t seq = sendSeq_;
    std::vector<uint8_t> out(size_t(8) + len + 16);
    out[0] = uint8_t(len); out[1] = uint8_t(len >> 8); out[2] = uint8_t(len >> 16); out[3] = uint8_t(len >> 24);
    out[4] = uint8_t(type); out[5] = uint8_t(type >> 8);
    out[6] = 0; out[7] = 0;

    uint8_t seqLe[8];
    for (int i = 0; i < 8; ++i) seqLe[i] = uint8_t(seq >> (i * 8));
    uint8_t nonce[12];
    memcpy(nonce, sendNoncePrefix_, 4);
    memcpy(nonce + 4, seqLe, 8);
    uint8_t aad[16];
    memcpy(aad, out.data(), 8);
    memcpy(aad + 8, seqLe, 8);

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = nonce; ai.cbNonce = 12;
    ai.pbAuthData = aad; ai.cbAuthData = 16;
    ai.pbTag = out.data() + 8 + len; ai.cbTag = 16;

    uint8_t dummy = 0;
    PUCHAR inPtr = len ? const_cast<PUCHAR>(payload) : &dummy;
    ULONG cbOut = 0;
    NTSTATUS st = BCryptEncrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKeySend_), inPtr, len, &ai, nullptr, 0,
                                len ? out.data() + 8 : &dummy, len, &cbOut, 0);
    if (st != 0 || cbOut != len) return false;
    ++sendSeq_;
    int err = 0;
    if (sendAll(s_, out.data(), out.size(), &err)) return true;
    noteFailure(L"envio", err);
    return false;
}

bool EncryptedChannel::recvMsg(uint16_t& type, std::vector<uint8_t>& payload) {
    if (!keysSet_ || s_ == INVALID_SOCKET) return false;
    uint8_t hdr[8];
    int err = 0;
    if (!recvAll(s_, hdr, 8, &err)) { noteFailure(L"recebimento", err); return false; }
    uint32_t len = uint32_t(hdr[0]) | (uint32_t(hdr[1]) << 8) | (uint32_t(hdr[2]) << 16) | (uint32_t(hdr[3]) << 24);
    if (len > proto::kMaxRecord) return false;
    uint16_t msgType = uint16_t(hdr[4]) | (uint16_t(hdr[5]) << 8);

    std::vector<uint8_t> ct(size_t(len) + 16);
    if (!recvAll(s_, ct.data(), ct.size(), &err)) { noteFailure(L"recebimento", err); return false; }
    lastRecvMs_ = nowMs();

    const uint64_t seq = recvSeq_;
    uint8_t seqLe[8];
    for (int i = 0; i < 8; ++i) seqLe[i] = uint8_t(seq >> (i * 8));
    uint8_t nonce[12];
    memcpy(nonce, recvNoncePrefix_, 4);
    memcpy(nonce + 4, seqLe, 8);
    uint8_t aad[16];
    memcpy(aad, hdr, 8);
    memcpy(aad + 8, seqLe, 8);

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = nonce; ai.cbNonce = 12;
    ai.pbAuthData = aad; ai.cbAuthData = 16;
    ai.pbTag = ct.data() + len; ai.cbTag = 16;

    payload.resize(len);
    uint8_t dummy = 0;
    ULONG cbOut = 0;
    NTSTATUS st = BCryptDecrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKeyRecv_), ct.data(), len, &ai, nullptr, 0,
                                len ? payload.data() : &dummy, len, &cbOut, 0);
    if (st != 0 || cbOut != len) return false;
    ++recvSeq_;
    type = msgType;
    return true;
}

} // namespace net
