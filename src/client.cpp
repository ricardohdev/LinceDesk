#include "client.h"
#include "crypto.h"
#include "codec.h"
#include "common.h"
#include "h264.h"
#include <algorithm>
#include <cstring>
#include <cstdio>

namespace {

std::wstring baseNameClient(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? path : path.substr(p + 1);
}

std::wstring makeUniquePathClient(const std::wstring& dir, const std::wstring& fileName) {
    std::wstring stem = fileName, ext;
    size_t dot = fileName.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        stem = fileName.substr(0, dot);
        ext = fileName.substr(dot);
    }
    std::wstring candidate = dir + L"\\" + fileName;
    for (int i = 1; i < 10000; ++i) {
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW((candidate + L".part").c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
        candidate = dir + L"\\" + stem + L" (" + std::to_wstring(i) + L")" + ext;
    }
    return dir + L"\\" + std::to_wstring(GetTickCount64()) + L"_" + fileName;
}

void w16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void w32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8)); }

} // namespace

ClientSession::ClientSession() = default;

ClientSession::~ClientSession() {
    close();
}

bool ClientSession::parseSessionInfo(const std::vector<uint8_t>& payload, ClientSessionInfo& info) {
    net::ByteReader r(payload);
    std::string hostNameUtf8;
    uint16_t tcount = 0;
    if (!r.str(hostNameUtf8, 512) || !r.u16(tcount) || tcount == 0 || tcount > 64) return false;
    info.hostName = wide(hostNameUtf8);
    for (uint16_t i = 0; i < tcount; ++i) {
        ClientTarget t;
        std::string labelUtf8;
        int32_t l = 0, tp = 0, rt = 0, bt = 0, mi = 0;
        if (!r.str(labelUtf8, 512) || !r.i32(l) || !r.i32(tp) || !r.i32(rt) || !r.i32(bt) || !r.i32(mi)) return false;
        t.label = wide(labelUtf8);
        t.rect = { l, tp, rt, bt };
        t.monitorIndex = mi;
        info.targets.push_back(t);
    }
    uint16_t cur = 0, fps = 30, tile = 64;
    uint32_t flags = 0;
    if (!r.u16(cur) || !r.u16(fps) || !r.u32(flags) || !r.u16(tile)) return false;
    info.currentTarget = std::clamp<int>(cur, 0, int(info.targets.size()) - 1);
    info.fps = fps ? fps : 30;
    info.flags = flags;
    info.tileSize = tile ? tile : 64;
    return true;
}

bool ClientSession::connectTo(const std::string& host, uint16_t port, const std::string& password,
                              ClientSessionInfo& infoOut, std::wstring& err, int timeoutMs) {
    if (sock_ != INVALID_SOCKET) { err = L"Sessão já conectada."; return false; }
    host_ = host; port_ = port; password_ = password;
    fatal_ = false;
    busy_ = false;
    auto fail = [&](const std::wstring& msg) -> bool {
        err = msg;
        if (sock_ != INVALID_SOCKET) net::closeSocket(sock_);
        return false;
    };
    auto refuse = [&](const std::wstring& msg) -> bool { fatal_ = true; return fail(msg); };
    SOCKET s = net::tcpConnect(host, port, timeoutMs, err);
    if (s == INVALID_SOCKET) return false;
    sock_ = s;
    net::setNoDelay(sock_, true);
    net::enableKeepAlive(sock_, 10000, 2000);
    net::setTimeouts(sock_, 10000, 10000);

    uint8_t cnonce[32];
    if (!crypto::randomBytes(cnonce, sizeof(cnonce))) return fail(L"Falha ao gerar números aleatórios.");
    uint8_t chello[proto::kCHelloSize] = {};
    w32(chello, proto::kMagic);
    w16(chello + 4, proto::kVersion);
    w16(chello + 6, proto::CH_BUSY_NAME);
    memcpy(chello + 8, cnonce, 32);
    if (!net::sendAll(sock_, chello, sizeof(chello))) return fail(L"Falha de rede ao iniciar a conexão.");

    uint8_t sheader[proto::kSHeaderSize];
    if (!net::recvAll(sock_, sheader, sizeof(sheader))) return fail(L"O servidor não respondeu ao handshake.");
    uint32_t magic = uint32_t(sheader[0]) | (uint32_t(sheader[1]) << 8) | (uint32_t(sheader[2]) << 16) | (uint32_t(sheader[3]) << 24);
    uint16_t version = uint16_t(sheader[4]) | (uint16_t(sheader[5]) << 8);
    uint16_t status = uint16_t(sheader[6]) | (uint16_t(sheader[7]) << 8);
    if (magic != proto::kMagic || version != proto::kVersion) return refuse(L"O computador remoto usa uma versão incompatível do LinceDesk.");
    if (status == proto::HS_BUSY) {
        busy_ = true;
        return fail(L"O computador remoto já está em uma sessão ativa. Tente novamente em instantes.");
    }
    if (status == proto::HS_LOCKED) return fail(L"Muitas tentativas de senha. Aguarde 30 segundos e tente novamente.");
    if (status != proto::HS_OK) return fail(L"O servidor recusou a conexão (código " + std::to_wstring(status) + L").");

    const uint8_t* snonce = sheader + 8;
    net::HandshakeKeys hk;
    net::deriveHandshakeKeys(password, cnonce, snonce, hk);
    if (!net::sendAll(sock_, hk.clientProof, 32)) return fail(L"Falha de rede ao enviar a autenticação.");
    uint8_t authReply[proto::kAuthReplySize];
    if (!net::recvAll(sock_, authReply, sizeof(authReply))) return fail(L"O servidor encerrou a conexão durante a autenticação.");
    if (authReply[0] != 1) return refuse(L"Senha incorreta. Confira a senha exibida no computador remoto.");
    if (!crypto::constantTimeEqual(authReply + 1, hk.serverProof, 32)) return refuse(L"Falha na autenticação mútua do servidor.");

    channel_.attach(sock_);
    if (!channel_.setKeys(hk.encC2S, hk.nonceC2S, hk.encS2C, hk.nonceS2C)) return fail(L"Falha ao inicializar a criptografia AES-256-GCM.");

    {
        net::ByteWriter w;
        w.str(getComputerNameUtf8());
        w.u32(proto::kVersion);
        w.u32((h264::decoderAvailable() ? uint32_t(proto::CAP_H264) : 0u) | uint32_t(proto::CAP_CURSOR) | uint32_t(proto::CAP_FILE_ACK) |
              (h264::hevcDecodeSupport() == h264::HevcSupport::Ok ? uint32_t(proto::CAP_HEVC) : 0u) | uint32_t(proto::CAP_EXACT) | uint32_t(proto::CAP_TILE_XOR));
        if (!channel_.sendMsg(proto::MSG_CLIENT_HELLO, w.vec())) return fail(L"Falha ao enviar o hello.");
    }

    net::setTimeouts(sock_, 45000, 10000); // someone at the host may have to approve the connection (30 s)
    uint16_t type = 0;
    std::vector<uint8_t> payload;
    for (int tries = 0; tries < 4; ++tries) {
        if (!channel_.recvMsg(type, payload)) return fail(L"Conexão encerrada antes do início da sessão.");
        if (type == proto::MSG_SESSION_INFO) break;
        if (type == proto::MSG_DISCONNECT) {
            std::wstring why = wide(std::string(reinterpret_cast<const char*>(payload.data()), payload.size()));
            return refuse(why.empty() ? L"Conexão recusada pelo computador remoto." : why);
        }
        if (type == proto::MSG_BUSY) {
            busy_ = true;
            net::ByteReader r(payload);
            std::string name;
            if (!r.str(name, 256)) name.clear();
            std::wstring who;
            for (wchar_t c : wide(name)) if (c >= 32 && c != 127 && who.size() < 64) who += c;
            if (who.empty()) return fail(L"O computador remoto já está em uma sessão ativa. Tente novamente em instantes.");
            // Our own name: most likely a session lost in a network drop, which the host has yet to give up on.
            fatal_ = lstrcmpiW(who.c_str(), wide(getComputerNameUtf8()).c_str()) != 0;
            return fail(who + L" já está conectado.");
        }
        if (type == proto::MSG_PING) { channel_.sendMsg(proto::MSG_PONG, payload); tries--; continue; }
    }
    if (type != proto::MSG_SESSION_INFO) return fail(L"Resposta inesperada do servidor.");
    ClientSessionInfo info;
    if (!parseSessionInfo(payload, info)) return fail(L"Informações de sessão inválidas.");
    targetCount_ = int(info.targets.size());
    info_ = info;
    frameTarget_ = info.currentTarget;
    infoOut = info;
    alive_ = true;
    closing_ = false;
    senderStop_ = false;
    return true;
}

void ClientSession::start(ClientCallbacks callbacks) {
    cb_ = std::move(callbacks);
    net::setTimeouts(sock_, 12000, 20000); // the host sends a ping every 2 s
    net::setNoDelay(sock_, true);
    statWindowMs_ = net::nowMs();
    statFrames_ = 0;
    statBytes_ = 0;
    fps_ = 0; mbps_ = 0; latencyMs_ = -1;
    lastPingMs_ = 0;
    wifi_.begin(sock_);
    window_.enable((info_.flags & proto::SF_FILE_ACK) != 0);
    fileLane_.start([this](uint16_t type, std::vector<uint8_t>& p) { handleFileMessage(type, p); });
    rxThread_ = std::thread([this] { rxLoop(); });
    sendThread_ = std::thread([this] { senderLoop(); });
}

void ClientSession::close() {
    closing_ = true;
    alive_ = false;
    if (sock_ != INVALID_SOCKET) ::shutdown(sock_, SD_BOTH);
    senderStop_ = true;
    outCv_.notify_all();
    if (rxThread_.joinable() && rxThread_.get_id() != std::this_thread::get_id()) rxThread_.join();
    if (sendThread_.joinable() && sendThread_.get_id() != std::this_thread::get_id()) sendThread_.join();
    wifi_.end();
    fileLane_.stop();
    channel_.attach(INVALID_SOCKET);
    if (sock_ != INVALID_SOCKET) net::closeSocket(sock_);
    cleanupIncoming();
    {
        std::lock_guard<std::mutex> lk(outMx_);
        outQueue_.clear();
    }
}

void ClientSession::finishFromRx(const std::wstring& reason, bool callClosed) {
    alive_ = false;
    if (sock_ != INVALID_SOCKET) ::shutdown(sock_, SD_BOTH);
    fileLane_.stop();
    cleanupIncoming();
    senderStop_ = true;
    outCv_.notify_all();
    if (callClosed) {
        auto cb = cb_.onClosed;
        if (cb) cb(reason);
    }
}

void ClientSession::sendPingIfDue(bool force) {
    uint64_t now = net::nowMs();
    if (!force && now - lastPingMs_ < 2000) return;
    lastPingMs_ = now;
    net::ByteWriter w;
    w.u64(now);
    if (!channel_.sendMsg(proto::MSG_PING, w.vec())) {
        alive_ = false;
        if (sock_ != INVALID_SOCKET) ::shutdown(sock_, SD_BOTH);
    }
}

void ClientSession::sendTransferEvent(const ClientTransferEvent& ev) {
    auto cb = cb_.onTransfer;
    if (cb) cb(ev);
}

void ClientSession::rxLoop() {
    std::wstring reason;
    closeReason_.clear();
    uint64_t lastStat = net::nowMs();
    statWindowMs_ = lastStat;
    explainHevc();
    while (alive_) {
        uint16_t type = 0;
        std::vector<uint8_t> payload;
        bool ok = channel_.recvMsg(type, payload);
        if (!ok) {
            reason = L"Conexão perdida com o computador remoto.";
            break;
        }
        bool keep = true;
        handleMessage(type, payload, keep);
        if (!keep) {
            reason = closeReason_.empty() ? L"Conexão encerrada." : closeReason_;
            break;
        }
        sendPingIfDue();
        uint64_t now = net::nowMs();
        if (now - lastStat >= 1000) {
            double sec = double(now - lastStat) / 1000.0;
            fps_ = double(statFrames_) / sec;
            mbps_ = double(statBytes_) / sec / 1e6;
            statFrames_ = 0;
            statBytes_ = 0;
            lastStat = now;
        }
    }
    if (decoder_) decoder_->shutdown(); // Media Foundation objects are released on the thread that created them
    if (closing_.load()) reason.clear();
    else if (reason.empty()) reason = L"Conexão encerrada.";
    finishFromRx(reason, !closing_.load());
}

void ClientSession::handleMessage(uint16_t type, std::vector<uint8_t>& payload, bool& keepGoing) {
    net::ByteReader r(payload);
    switch (type) {
        case proto::MSG_VIDEO_FRAME: {
            bool ok = applyFrame(payload);
            if (!ok) {
                keepGoing = false;
                closeReason_ = L"Erro ao decodificar a imagem recebida.";
                return;
            }
            ++statFrames_;
            statBytes_ += payload.size();
            if (cb_.onFrame) cb_.onFrame();
            return;
        }
        case proto::MSG_VIDEO_H264: {
            if (!applyH264(payload)) {
                keepGoing = false;
                if (closeReason_.empty()) closeReason_ = L"Erro ao decodificar o vídeo H.264 recebido.";
                return;
            }
            ++statFrames_;
            statBytes_ += payload.size();
            if (cb_.onFrame) cb_.onFrame();
            return;
        }
        case proto::MSG_EXACT_TILES: {
            if (!applyExact(payload)) {
                keepGoing = false;
                closeReason_ = L"Erro ao decodificar a imagem recebida.";
                return;
            }
            ++statFrames_;
            statBytes_ += payload.size();
            if (cb_.onFrame) cb_.onFrame();
            return;
        }
        case proto::MSG_CLIPBOARD: {
            if (payload.size() > proto::kMaxClipboard) return;
            std::wstring text = wide(std::string(reinterpret_cast<const char*>(payload.data()), payload.size()));
            if (cb_.onClipboard) cb_.onClipboard(text);
            return;
        }
        case proto::MSG_FILE_OFFER:
        case proto::MSG_FILE_CHUNK:
        case proto::MSG_FILE_END:
            fileLane_.push(type, std::move(payload));
            return;
        case proto::MSG_FILE_ACK:
            window_.onAck();
            return;
        case proto::MSG_FILE_ACCEPT: {
            uint32_t id = 0; uint8_t status = 1;
            if (!r.u32(id) || !r.u8(status)) { keepGoing = false; closeReason_ = L"Pacote de arquivo inválido."; return; }
            handleAccept(id, status);
            return;
        }
        case proto::MSG_PING:
            channel_.sendMsg(proto::MSG_PONG, payload);
            return;
        case proto::MSG_PONG: {
            uint64_t ts = 0;
            if (payload.size() >= 8) {
                for (int i = 0; i < 8; ++i) ts |= uint64_t(payload[i]) << (i * 8);
                uint64_t now = net::nowMs();
                if (now >= ts && now - ts < 60000) latencyMs_ = int(now - ts);
            }
            return;
        }
        case proto::MSG_SESSION_INFO: {
            ClientSessionInfo info;
            if (!parseSessionInfo(payload, info)) return;
            info_ = info;
            targetCount_ = int(info.targets.size());
            if (cb_.onSessionInfo) cb_.onSessionInfo(info);
            explainHevc();
            return;
        }
        case proto::MSG_CURSOR: {
            ClientCursor c;
            if (!r.u8(c.kind)) return;
            if (c.kind == proto::CURSOR_SYSTEM) {
                if (!r.u16(c.systemId)) return;
            } else if (c.kind == proto::CURSOR_CUSTOM) {
                uint16_t w = 0, h = 0, hx = 0, hy = 0;
                if (!r.u16(w) || !r.u16(h) || !r.u16(hx) || !r.u16(hy)) return;
                if (w == 0 || h == 0 || w > proto::kMaxCursorSize || h > proto::kMaxCursorSize || hx >= w || hy >= h) return;
                c.w = w; c.h = h; c.hotX = hx; c.hotY = hy;
                c.bgra.resize(size_t(w) * h * 4);
                if (!r.bytes(c.bgra.data(), c.bgra.size())) return;
            } else if (c.kind != proto::CURSOR_DEFAULT) {
                return;
            }
            if (cb_.onCursor) cb_.onCursor(c);
            return;
        }
        case proto::MSG_NOTIFY: {
            std::wstring text = wide(std::string(reinterpret_cast<const char*>(payload.data()), payload.size()));
            if (cb_.onNotice) cb_.onNotice(text);
            return;
        }
        case proto::MSG_DISCONNECT: {
            std::string txt(reinterpret_cast<const char*>(payload.data()), payload.size());
            std::wstring reason = wide(txt);
            peerClosed_ = true;
            closeReason_ = reason.empty() ? L"Conexão encerrada pelo computador remoto." : reason;
            keepGoing = false;
            return;
        }
        default:
            return;
    }
}

// Runs on the file thread; incoming_ is only touched there while the session is active.
void ClientSession::handleFileMessage(uint16_t type, std::vector<uint8_t>& payload) {
    if (type == proto::MSG_FILE_CHUNK && (info_.flags & proto::SF_FILE_ACK)) {
        struct Ack {
            net::EncryptedChannel& ch;
            uint32_t id = 0;
            ~Ack() { net::ByteWriter w; w.u32(id); ch.sendMsg(proto::MSG_FILE_ACK, w.vec()); }
        } ack{ channel_ };
        net::ByteReader(payload).u32(ack.id);
        writeFileMessage(type, payload);
    } else {
        writeFileMessage(type, payload);
    }
}

void ClientSession::writeFileMessage(uint16_t type, std::vector<uint8_t>& payload) {
    net::ByteReader r(payload);
    switch (type) {
        case proto::MSG_FILE_OFFER: {
            uint32_t id = 0; uint64_t size = 0; std::string nameUtf8;
            if (!r.u32(id) || !r.u64(size) || !r.str(nameUtf8, 1024)) { ::shutdown(sock_, SD_BOTH); return; }
            uint8_t status = 1;
            std::wstring name = sanitizeFileName(wide(nameUtf8));
            if (incoming_.count(id) == 0 && size <= (1ull << 42)) {
                std::wstring dir = getReceivedDir();
                std::wstring finalPath = makeUniquePathClient(dir, name);
                std::wstring partPath = finalPath + L".part";
                HANDLE h = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    Incoming in;
                    in.id = id; in.name = name; in.finalPath = finalPath; in.partPath = partPath;
                    in.size = size; in.received = 0; in.file = h; in.error = false; in.lastNotify = 0;
                    incoming_[id] = in;
                    status = 0;
                    ClientTransferEvent ev;
                    ev.outgoing = false; ev.name = name; ev.total = size; ev.cur = 0;
                    ev.text = L"Recebendo " + name;
                    sendTransferEvent(ev);
                }
            }
            net::ByteWriter w; w.u32(id); w.u8(status);
            channel_.sendMsg(proto::MSG_FILE_ACCEPT, w.vec());
            return;
        }
        case proto::MSG_FILE_CHUNK: {
            uint32_t id = 0, len = 0;
            if (!r.u32(id) || !r.u32(len) || r.remaining() < len) { ::shutdown(sock_, SD_BOTH); return; }
            auto it = incoming_.find(id);
            if (it == incoming_.end()) return;
            Incoming& in = it->second;
            if (in.error) return;
            if (in.received + len > in.size) { in.error = true; return; }
            const uint8_t* data = payload.data() + (payload.size() - r.remaining());
            DWORD written = 0;
            if (len > 0 && (!WriteFile(in.file, data, len, &written, nullptr) || written != len)) { in.error = true; return; }
            in.received += len;
            uint64_t now = net::nowMs();
            if (now - in.lastNotify >= 120) {
                in.lastNotify = now;
                ClientTransferEvent ev;
                ev.outgoing = false; ev.name = in.name; ev.total = in.size; ev.cur = in.received;
                ev.text = L"Recebendo " + in.name;
                sendTransferEvent(ev);
            }
            return;
        }
        case proto::MSG_FILE_END: {
            uint32_t id = 0;
            if (!r.u32(id)) { ::shutdown(sock_, SD_BOTH); return; }
            auto it = incoming_.find(id);
            if (it == incoming_.end()) return;
            Incoming in = it->second;
            incoming_.erase(it);
            if (in.file != INVALID_HANDLE_VALUE) CloseHandle(in.file);
            bool ok = !in.error && in.received == in.size;
            if (ok) ok = MoveFileExW(in.partPath.c_str(), in.finalPath.c_str(), 0) != FALSE;
            if (!ok) DeleteFileW(in.partPath.c_str());
            ClientTransferEvent ev;
            ev.outgoing = false; ev.name = in.name; ev.done = true; ev.failed = !ok;
            ev.total = in.size; ev.cur = ok ? in.size : in.received;
            if (ok) ev.text = L"Arquivo recebido: " + in.name + L" — salvo em " + in.finalPath;
            else ev.text = L"Falha ao receber o arquivo " + in.name + L".";
            sendTransferEvent(ev);
            return;
        }
    }
}

bool ClientSession::applyFrame(std::vector<uint8_t>& payload) {
    net::ByteReader r(payload);
    uint32_t frameId = 0, w = 0, h = 0;
    uint16_t target = 0, tileCount = 0;
    uint8_t flags = 0, res1 = 0;
    uint16_t res2 = 0;
    if (!r.u32(frameId) || !r.u32(w) || !r.u32(h) || !r.u16(target) || !r.u16(tileCount) || !r.u8(flags) || !r.u8(res1) || !r.u16(res2)) return false;
    (void)frameId;
    if (w == 0 || h == 0 || w > 16384 || h > 16384 || uint64_t(w) * h > 40000000ull) return false;
    bool reset = (flags & proto::FF_FULL) != 0;
    // rxFrame_ is owned exclusively by the receive thread until published as an immutable snapshot.
    if (reset || !rxFrame_ || rxW_ != int(w) || rxH_ != int(h)) {
        rxFrame_ = std::make_shared<std::vector<uint8_t>>(size_t(w) * h * 4, 0);
        rxW_ = int(w);
        rxH_ = int(h);
    }
    if (!readTiles(r, tileCount, int(w), int(h), rxFrame_->data())) return false;
    auto snap = freeFrame(rxFrame_->size());
    memcpy(snap->data(), rxFrame_->data(), rxFrame_->size());
    canvasCurrent_ = false;
    publishFrame(std::move(snap), target, false);
    return true;
}

// Draws count tiles, which must be all that is left in r, on a w x h BGRA picture.
bool ClientSession::readTiles(net::ByteReader& r, int count, int iw, int ih, uint8_t* dst) {
    const uint32_t w = uint32_t(iw), h = uint32_t(ih);
    const int maxTile = std::max(64, info_.tileSize * 2);
    for (int i = 0; i < count; ++i) {
        uint16_t x = 0, y = 0, tw = 0, th = 0;
        uint8_t codec = 0, reserved = 0;
        uint32_t dataSize = 0;
        if (!r.u16(x) || !r.u16(y) || !r.u16(tw) || !r.u16(th) || !r.u8(codec) || !r.u8(reserved) || !r.u32(dataSize)) return false;
        if (tw == 0 || th == 0 || tw > maxTile || th > maxTile) return false;
        if (uint32_t(x) + tw > w || uint32_t(y) + th > h) return false;
        if (r.remaining() < dataSize) return false;
        const uint8_t* src = nullptr;
        if (!r.view(src, dataSize)) return false;
        size_t rawSize = size_t(tw) * th * 4;
        const uint8_t* pixels = nullptr;
        if (codec == proto::TILE_RAW) {
            if (dataSize != rawSize) return false;
            pixels = src;
        } else if (codec == proto::TILE_LZ4 || codec == proto::TILE_XOR_LZ4) {
            tileBuf_.resize(rawSize);
            size_t ds = lz4Decompress(src, dataSize, tileBuf_.data(), rawSize);
            if (ds != rawSize) return false;
            pixels = tileBuf_.data();
        } else {
            return false;
        }
        size_t stride = size_t(w) * 4;
        size_t rowBytes = size_t(tw) * 4;
        uint8_t* dstBase = dst + size_t(y) * stride + size_t(x) * 4;
        if (codec == proto::TILE_XOR_LZ4) {
            for (uint16_t row = 0; row < th; ++row) xorBytes(dstBase + size_t(row) * stride, pixels + size_t(row) * rowBytes, rowBytes);
            continue;
        }
        for (uint16_t row = 0; row < th; ++row) {
            memcpy(dstBase + size_t(row) * stride, pixels + size_t(row) * rowBytes, rowBytes);
        }
    }
    return r.remaining() == 0;
}

void ClientSession::ackFrame(uint32_t frameId) {
    net::ByteWriter aw;
    aw.u32(frameId);
    channel_.sendMsg(proto::MSG_FRAME_ACK, aw.vec());
}

// Brings the canvas up to date with the picture on screen. False when there is no picture of this size yet.
bool ClientSession::prepareCanvas(int w, int h) {
    if (rxW_ != w || rxH_ != h || !presentFrame_) return false; // only this thread replaces presentFrame_
    const size_t bytes = size_t(w) * h * 4;
    if (canvasCurrent_ && canvas_.size() == bytes) return true;
    canvas_.resize(bytes);
    const uint8_t* src = presentFrame_->data();
    if (presentNv12_) h264::nv12ToBgra(src, w, src + size_t(w) * h, (w + 1) / 2 * 2, w, h, canvas_.data(), w * 4);
    else memcpy(canvas_.data(), src, bytes);
    canvasCurrent_ = true;
    return true;
}

bool ClientSession::applyExact(std::vector<uint8_t>& payload) {
    net::ByteReader r(payload);
    uint32_t frameId = 0, w = 0, h = 0;
    uint16_t target = 0, tileCount = 0;
    if (!r.u32(frameId) || !r.u32(w) || !r.u32(h) || !r.u16(target) || !r.u16(tileCount)) return false;
    if (w == 0 || h == 0 || w > 16384 || h > 16384 || uint64_t(w) * h > 40000000ull) return false;
    ackFrame(frameId);
    if (!prepareCanvas(int(w), int(h))) { // the video before it could not be decoded: start over
        requestKeyframe();
        return true;
    }
    if (!readTiles(r, tileCount, int(w), int(h), canvas_.data())) return false;
    auto snap = freeFrame(canvas_.size());
    memcpy(snap->data(), canvas_.data(), canvas_.size());
    publishFrame(std::move(snap), target, false);
    return true;
}

// A buffer nobody else is reading: at 1080p this avoids allocating and clearing 8 MB per frame.
std::shared_ptr<std::vector<uint8_t>> ClientSession::freeFrame(size_t bytes) {
    for (auto& f : framePool_) {
        if (f.use_count() != 1) continue; // still published or being painted
        std::atomic_thread_fence(std::memory_order_acquire);
        if (f->size() != bytes) f->assign(bytes, 0);
        return f;
    }
    auto f = std::make_shared<std::vector<uint8_t>>(bytes, 0);
    if (framePool_.size() < 4) framePool_.push_back(f);
    return f;
}

void ClientSession::publishFrame(std::shared_ptr<std::vector<uint8_t>> snap, int target, bool nv12) {
    static std::atomic<uint64_t> serial{0};
    // The UI copies the shared_ptr under a very short lock and never blocks the receiver.
    {
        std::lock_guard<std::mutex> lk(frameMx_);
        presentFrame_ = std::move(snap);
        presentNv12_ = nv12;
        presentSerial_ = ++serial;
        fw_ = rxW_;
        fh_ = rxH_;
        presentTarget_ = target;
    }
    frameTarget_ = target;
}

void ClientSession::requestKeyframe() {
    if (keyRequested_) return;
    keyRequested_ = true;
    channel_.sendMsg(proto::MSG_REQUEST_KEYFRAME, nullptr, 0);
}

void ClientSession::refuseHevc() {
    if (hevcRefused_) return;
    hevcRefused_ = true;
    keyRequested_ = true;
    decoderNeedsKey_ = true;
    if (decoder_) decoder_->shutdown();
    appendLogFile(L"O vídeo H.265 não funcionou neste computador; pedindo H.264.");
    const uint8_t flags = proto::KEYFRAME_NO_HEVC;
    channel_.sendMsg(proto::MSG_REQUEST_KEYFRAME, &flags, 1);
}

void ClientSession::explainHevc() {
    if (hevcExplained_ || !(info_.flags & proto::SF_HEVC)) return;
    hevcExplained_ = true;
    const h264::HevcSupport s = h264::hevcDecodeSupport();
    if (s == h264::HevcSupport::Ok || !cb_.onNotice) return;
    cb_.onNotice(s == h264::HevcSupport::NoExtension
        ? L"H.265 está ligado no servidor, mas falta neste PC a extensão de vídeo HEVC da Microsoft Store. Usando H.264."
        : L"H.265 está ligado no servidor, mas a placa de vídeo deste PC não o decodifica. Usando H.264.");
}

bool ClientSession::applyH264(std::vector<uint8_t>& payload) {
    net::ByteReader r(payload);
    uint32_t frameId = 0, w = 0, h = 0, cw = 0, ch = 0;
    uint16_t target = 0;
    uint8_t flags = 0, reserved = 0;
    if (!r.u32(frameId) || !r.u32(w) || !r.u32(h) || !r.u32(cw) || !r.u32(ch) || !r.u16(target) || !r.u8(flags) || !r.u8(reserved)) return false;
    if (w == 0 || h == 0 || w > 16384 || h > 16384 || uint64_t(w) * h > 40000000ull) return false;
    if (cw < w || ch < h || cw > w + 64 || ch > h + 64) return false;
    ackFrame(frameId); // on receipt, before decoding: the server measures network delay, not our decode time
    const uint8_t* keep = nullptr;
    const int cols = (int(w) + proto::kTileSize - 1) / proto::kTileSize, rows = (int(h) + proto::kTileSize - 1) / proto::kTileSize;
    if ((flags & proto::H264_KEEP) && !r.view(keep, (size_t(cols) * rows + 7) / 8)) return false;
    size_t len = r.remaining();
    const uint8_t* au = nullptr;
    if (len == 0 || !r.view(au, len)) return false;
    const bool key = (flags & proto::H264_KEY) != 0;

    const bool hevc = (flags & proto::H264_HEVC) != 0;
    const h264::Codec codec = hevc ? h264::Codec::HEVC : h264::Codec::H264;
    if (hevc && hevcRefused_) return true; // sent before the host learned about it

    if (!decoder_) decoder_ = std::make_unique<h264::Decoder>();
    if (!decoder_->ready() || decoder_->codec() != codec || decoder_->codedWidth() != int(cw) || decoder_->codedHeight() != int(ch)) {
        std::wstring err;
        if (!decoder_->init(int(cw), int(ch), err, codec)) {
            if (hevc) {
                appendLogFile(L"H.265: " + err);
                refuseHevc();
                return true;
            }
            closeReason_ = L"Falha ao iniciar o decodificador H.264: " + err;
            return false;
        }
        decoderNeedsKey_ = true;
    }
    if (decoderNeedsKey_ && !key) {
        requestKeyframe(); // P-frames are useless until the decoder has seen an IDR
        return true;
    }
    if (keep && !prepareCanvas(int(w), int(h))) keep = nullptr;
    rxFrame_.reset(); // tiles restart from a full frame if the host ever leaves H.264
    rxW_ = int(w);
    rxH_ = int(h);
    const bool nv12 = nv12Out_.load() && !keep;
    auto frame = freeFrame(nv12 ? h264::nv12Size(int(w), int(h)) : size_t(w) * h * 4);
    bool got = false;
    if (!decoder_->decode(au, len, int(w), int(h), frame->data(), got, nv12)) {
        if (hevc && ++hevcTrouble_ >= 3) { refuseHevc(); return true; }
        // Recover instead of dropping the session: restart the decoder and ask for a fresh keyframe.
        decoder_->shutdown();
        decoderNeedsKey_ = true;
        requestKeyframe();
        return true;
    }
    if (key) {
        decoderNeedsKey_ = false;
        keyRequested_ = false;
    }
    if (!got) {
        if (hevc && ++hevcTrouble_ >= 3) refuseHevc();
        return true;
    }
    if (keep) {
        // Exact tiles stay as they are; the others take the video, in the picture shown and in the canvas alike.
        const size_t stride = size_t(w) * 4;
        for (int y = 0; y < int(h); ++y) {
            const int ty = y / proto::kTileSize;
            for (int tx = 0; tx < cols; ++tx) {
                const size_t i = size_t(ty) * cols + tx;
                const size_t at = size_t(y) * stride + size_t(tx) * proto::kTileSize * 4;
                const size_t n = size_t(std::min(proto::kTileSize, int(w) - tx * proto::kTileSize)) * 4;
                if (keep[i / 8] & (1u << (i % 8))) memcpy(frame->data() + at, canvas_.data() + at, n);
                else memcpy(canvas_.data() + at, frame->data() + at, n);
            }
        }
    } else {
        canvasCurrent_ = false;
    }
    publishFrame(std::move(frame), target, nv12);
    return true;
}

bool ClientSession::snapshotFrame(std::shared_ptr<const std::vector<uint8_t>>& data, int& w, int& h, int& target) {
    VideoFrame f;
    if (!snapshotVideo(f)) return false;
    data = f.data;
    w = f.w; h = f.h; target = f.target;
    if (f.nv12) {
        auto bgra = std::make_shared<std::vector<uint8_t>>(size_t(w) * h * 4);
        h264::nv12ToBgra(f.data->data(), w, f.data->data() + size_t(w) * h, (w + 1) / 2 * 2, w, h, bgra->data(), w * 4);
        data = std::move(bgra);
    }
    return true;
}

bool ClientSession::snapshotVideo(VideoFrame& f) {
    std::lock_guard<std::mutex> lk(frameMx_);
    f = { presentFrame_, fw_, fh_, presentTarget_, presentNv12_, presentSerial_ };
    return f.data && f.w > 0 && f.h > 0 && !f.data->empty();
}

bool ClientSession::frameSize(int& w, int& h) {
    std::lock_guard<std::mutex> lk(frameMx_);
    w = fw_; h = fh_;
    return fw_ > 0 && fh_ > 0;
}

int ClientSession::currentTarget() {
    int t = frameTarget_.load();
    return t;
}

void ClientSession::requestTarget(int idx) {
    if (idx < 0 || idx >= targetCount_.load()) return;
    net::ByteWriter w; w.u16(uint16_t(idx));
    channel_.sendMsg(proto::MSG_REQUEST_TARGET, w.vec());
}

void ClientSession::requestFps(int fps) {
    net::ByteWriter w; w.u16(uint16_t(fps));
    channel_.sendMsg(proto::MSG_REQUEST_FPS, w.vec());
}

void ClientSession::sendMouse(uint8_t action, uint8_t button, int32_t data, uint16_t nx, uint16_t ny) {
    net::ByteWriter w;
    w.u8(action); w.u8(button); w.i32(data); w.u16(nx); w.u16(ny);
    channel_.sendMsg(proto::MSG_MOUSE, w.vec());
}

void ClientSession::sendKey(uint16_t vk, uint16_t scan, uint32_t flags) {
    net::ByteWriter w;
    w.u16(vk); w.u16(scan); w.u32(flags);
    channel_.sendMsg(proto::MSG_KEY, w.vec());
}

void ClientSession::sendClipboardUtf8(const std::string& text) {
    if (text.size() > proto::kMaxClipboard) return;
    channel_.sendMsg(proto::MSG_CLIPBOARD, reinterpret_cast<const uint8_t*>(text.data()), uint32_t(text.size()));
}

void ClientSession::sendSas() {
    channel_.sendMsg(proto::MSG_SAS, nullptr, 0);
}

bool ClientSession::sendFile(const std::wstring& path, std::wstring& err) {
    if (!alive_.load()) { err = L"Sem conexão ativa."; return false; }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"Não foi possível abrir o arquivo."; return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    CloseHandle(h);
    auto job = std::make_shared<OutJob>();
    job->id = nextFileId_.fetch_add(1);
    if (job->id == 0) job->id = nextFileId_.fetch_add(1);
    job->path = path;
    job->name = baseNameClient(path);
    job->size = uint64_t(sz.QuadPart);
    {
        std::lock_guard<std::mutex> lk(outMx_);
        outQueue_.push_back(job);
    }
    net::ByteWriter w;
    w.u32(job->id); w.u64(job->size); w.str(utf8(job->name));
    bool sent = channel_.sendMsg(proto::MSG_FILE_OFFER, w.vec());
    if (!sent) {
        job->accept = 3;
        outCv_.notify_all();
        err = L"Falha ao enviar a oferta de arquivo.";
        return false;
    }
    ClientTransferEvent ev;
    ev.outgoing = true; ev.name = job->name; ev.total = job->size; ev.cur = 0;
    ev.text = L"Enviando " + job->name;
    sendTransferEvent(ev);
    return true;
}

void ClientSession::handleAccept(uint32_t id, uint8_t status) {
    std::lock_guard<std::mutex> lk(outMx_);
    for (auto& job : outQueue_) {
        if (job->id == id) { job->accept = (status == 0) ? 1 : 2; break; }
    }
    outCv_.notify_all();
}

void ClientSession::senderLoop() {
    while (true) {
        std::shared_ptr<OutJob> job;
        {
            std::unique_lock<std::mutex> lk(outMx_);
            outCv_.wait(lk, [&] {
                if (senderStop_.load()) return true;
                if (outQueue_.empty()) return false;
                return outQueue_.front()->accept.load() != 0;
            });
            if (senderStop_.load()) break;
            job = outQueue_.front();
            int a = job->accept.load();
            outQueue_.pop_front();
            if (a != 1) {
                lk.unlock();
                ClientTransferEvent ev;
                ev.outgoing = true; ev.name = job->name; ev.done = true; ev.failed = true;
                ev.rejected = (a == 2);
                ev.text = (a == 2) ? (L"O computador remoto recusou o arquivo " + job->name + L".")
                                   : (L"Falha ao enviar o arquivo " + job->name + L".");
                sendTransferEvent(ev);
                continue;
            }
        }
        HANDLE h = CreateFileW(job->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            ClientTransferEvent ev;
            ev.outgoing = true; ev.name = job->name; ev.done = true; ev.failed = true;
            ev.text = L"Não foi possível abrir o arquivo " + job->name + L".";
            sendTransferEvent(ev);
            continue;
        }
        std::vector<uint8_t> buf(proto::kFileChunk);
        // A dropped connection must also wake the window wait, so it watches alive_.
        uint64_t sent = 0;
        bool failed = false;
        uint64_t lastNotify = 0;
        while (alive_.load() && !senderStop_.load()) {
            DWORD got = 0;
            if (!ReadFile(h, buf.data(), DWORD(window_.chunkSize()), &got, nullptr)) { failed = true; break; }
            if (got == 0) break;
            net::ByteWriter w;
            w.reserve(8 + got);
            w.u32(job->id); w.u32(got); w.bytes(buf.data(), got);
            if (!window_.acquire(got, alive_) || !channel_.sendMsg(proto::MSG_FILE_CHUNK, w.vec())) { failed = true; break; }
            sent += got;
            uint64_t now = net::nowMs();
            if (now - lastNotify >= 120) {
                lastNotify = now;
                ClientTransferEvent ev;
                ev.outgoing = true; ev.name = job->name; ev.total = job->size; ev.cur = sent;
                ev.text = L"Enviando " + job->name;
                sendTransferEvent(ev);
            }
        }
        CloseHandle(h);
        if (!failed && sent == job->size) {
            net::ByteWriter endW; endW.u32(job->id);
            if (!channel_.sendMsg(proto::MSG_FILE_END, endW.vec())) failed = true;
        } else if (!failed) {
            failed = true;
        }
        if (senderStop_.load() || !alive_.load()) failed = true;
        ClientTransferEvent ev;
        ev.outgoing = true; ev.name = job->name; ev.done = true; ev.failed = failed;
        ev.total = job->size; ev.cur = sent;
        ev.text = failed ? (L"Falha ao enviar o arquivo " + job->name + L".") : (L"Arquivo enviado: " + job->name);
        sendTransferEvent(ev);
    }
}

void ClientSession::cleanupIncoming() {
    for (auto& kv : incoming_) {
        if (kv.second.file != INVALID_HANDLE_VALUE) CloseHandle(kv.second.file);
        DeleteFileW(kv.second.partPath.c_str());
    }
    incoming_.clear();
}
