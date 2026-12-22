#include "net.h"
#include "server.h"
#include "crypto.h"
#include "codec.h"
#include "input.h"
#include "common.h"
#include "lane.h"
#include "h264.h"
#include "scaler.h"
#include "filelane.h"
#include "wifi.h"
#include "workpool.h"
#include "desktop.h"
#include <algorithm>
#include <deque>
#include <optional>
#include <unordered_map>
#include <cstdio>
#include <cstring>
#include <mmsystem.h>
#include <commctrl.h>

namespace {

constexpr DWORD kHandshakeTimeoutMs = 9000; // whole unauthenticated phase, not per read
constexpr int kMaxPreAuthPerIp = 8;
constexpr int kMaxPreAuthTotal = 32;
constexpr int kApprovalSeconds = 30;
constexpr DWORD kSessionRecvTimeoutMs = 12000; // clients answer a ping every 2 s; a dead session must free the slot soon
constexpr DWORD kSessionSendTimeoutMs = 20000;

std::wstring baseNameW(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? path : path.substr(p + 1);
}

std::wstring makeUniquePath(const std::wstring& dir, const std::wstring& fileName) {
    std::wstring stem = fileName, ext;
    size_t dot = fileName.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        stem = fileName.substr(0, dot);
        ext = fileName.substr(dot);
    }
    std::wstring candidate = dir + L"\\" + fileName;
    for (int i = 1; i < 10000; ++i) {
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW((candidate + L".part").c_str()) == INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
        candidate = dir + L"\\" + stem + L" (" + std::to_wstring(i) + L")" + ext;
    }
    return dir + L"\\" + std::to_wstring(GetTickCount64()) + L"_" + fileName;
}

struct IncomingFileState {
    uint32_t id = 0;
    std::wstring name;
    std::wstring finalPath;
    std::wstring partPath;
    uint64_t size = 0;
    uint64_t received = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool error = false;
    uint64_t lastNotify = 0;
};

struct OutJob {
    uint32_t id = 0;
    std::wstring path;
    std::wstring name;
    uint64_t size = 0;
    uint64_t sent = 0;
    std::atomic<int> accept{0}; // 0 pending, 1 accepted, 2 rejected
    HANDLE file = INVALID_HANDLE_VALUE;
    uint64_t lastNotify = 0;
};

struct PressedKey {
    uint16_t scan = 0;
    uint32_t flags = 0;
};

} // namespace

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(Server* server, SOCKET sock, std::string ip, std::string clientName,
            const net::HandshakeKeys& hk, std::vector<CaptureTarget> targets, int initialTarget, int fps, uint32_t clientCaps)
        : server_(server), sock_(sock), clientIp_(std::move(ip)), clientName_(std::move(clientName)),
          targets_(std::move(targets)), fps_(std::clamp(fps, 5, 60)), targetIndex_(initialTarget), clientCaps_(clientCaps), startMs_(net::nowMs()) {
        if (targets_.empty()) targets_.push_back(CaptureTarget{ 0, { 0, 0, 1, 1 }, L"Tela" });
        int clampedTarget = std::clamp(targetIndex_.load(), 0, int(targets_.size()) - 1);
        targetIndex_ = clampedTarget;
        channel_.attach(sock_);
        channel_.setKeys(hk.encS2C, hk.nonceS2C, hk.encC2S, hk.nonceC2S);
        // The pre-session handshake channel consumed MSG_CLIENT_HELLO as c2s record #0.
        channel_.setRecvSeq(1);
        window_.enable((clientCaps_ & proto::CAP_FILE_ACK) != 0);
        exactWindow_.enable(true);
    }

    ~Session() {
        cleanupTransfers();
        net::closeSocket(sock_);
    }

    bool begin() {
        net::setTimeouts(sock_, kSessionRecvTimeoutMs, kSessionSendTimeoutMs);
        if (!sendSessionInfo()) return false;
        fileLane_.start([this](uint16_t type, std::vector<uint8_t>& p) { handleFileMessage(type, p); });
        captureThread_ = std::thread([this] { captureLoop(); });
        fileThread_ = std::thread([this] { fileSendLoop(); });
        return true;
    }

    // Runs the receive loop on the caller thread. Returns when the session ends, after cleanup.
    void run() {
        net::setTimeouts(sock_, kSessionRecvTimeoutMs, kSessionSendTimeoutMs);
        net::enableKeepAlive(sock_, 10000, 2000);
        wifi_.begin(sock_);
        rxLoop();
        {
            std::lock_guard<std::mutex> lk(reasonMx_);
            if (stopReason_.empty()) {
                stopReason_ = L"Conexão perdida com o cliente.";
                if (const std::wstring why = channel_.failure(); !why.empty()) appendLogFile(L"Fim da conexão — " + why + L".");
            }
        }
        wifi_.end();
        alive_ = false;
        ::shutdown(sock_, SD_BOTH);
        outCv_.notify_all();
        if (captureThread_.joinable()) captureThread_.join();
        if (fileThread_.joinable()) fileThread_.join();
        fileLane_.stop();
        releaseInputs();
        server_->onSessionEnded(this);
    }

    void requestStop(const std::wstring& reason) {
        bool wasAlive = alive_.exchange(false);
        {
            std::lock_guard<std::mutex> lk(reasonMx_);
            if (stopReason_.empty()) stopReason_ = reason;
        }
        if (wasAlive) {
            std::string r = utf8(reason);
            if (!r.empty()) channel_.sendMsg(proto::MSG_DISCONNECT, reinterpret_cast<const uint8_t*>(r.data()), uint32_t(r.size()));
            // Half-close the send side so the client receives the DISCONNECT message and closes the socket.
            ::shutdown(sock_, SD_SEND);
        } else {
            ::shutdown(sock_, SD_BOTH);
        }
    }

    std::wstring stopReason() const {
        std::lock_guard<std::mutex> lk(reasonMx_);
        return stopReason_.empty() ? L"Conexão encerrada." : stopReason_;
    }

    std::wstring clientName() const { return wide(clientName_); }
    std::string clientIp() const { return clientIp_; }
    int latencyMs() const { return rttMs_.load(); }
    uint64_t startMs() const { return startMs_; }
    int targetIndex() const { return targetIndex_.load(); }
    size_t targetCount() const { std::lock_guard<std::mutex> lk(targetsMx_); return targets_.size(); }
    std::wstring targetLabel(int idx) const {
        std::lock_guard<std::mutex> lk(targetsMx_);
        return idx >= 0 && idx < int(targets_.size()) ? targets_[size_t(idx)].label : L"";
    }

    bool sendClipboardUtf8(const std::string& text) {
        if (!alive_ || !server_->clipboard_.load()) return false;
        if (text.size() > proto::kMaxClipboard) return false;
        return channel_.sendMsg(proto::MSG_CLIPBOARD, reinterpret_cast<const uint8_t*>(text.data()), uint32_t(text.size()));
    }

    bool queueOutgoingFile(const std::wstring& path, std::wstring& err) {
        if (!alive_) { err = L"Sem cliente conectado."; return false; }
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) { err = L"Não foi possível abrir o arquivo para leitura."; return false; }
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        CloseHandle(h);
        auto job = std::make_shared<OutJob>();
        job->id = nextFileId_.fetch_add(1);
        if (job->id == 0) job->id = nextFileId_.fetch_add(1);
        job->path = path;
        job->name = baseNameW(path);
        job->size = uint64_t(sz.QuadPart);
        {
            std::lock_guard<std::mutex> lk(outMx_);
            outQueue_.push_back(job);
        }
        net::ByteWriter w;
        w.u32(job->id); w.u64(job->size); w.str(utf8(job->name));
        if (!channel_.sendMsg(proto::MSG_FILE_OFFER, w.vec())) {
            err = L"Falha ao enviar a oferta de arquivo.";
            return false;
        }
        ServerEvent ev;
        ev.type = ServerEventType::Transfer;
        ev.direction = 2;
        ev.text = job->name;
        ev.total = job->size;
        ev.cur = 0;
        server_->postEvent(std::move(ev));
        return true;
    }

private:
    bool sendSessionInfo() {
        net::ByteWriter w;
        w.str(getComputerNameUtf8());
        std::lock_guard<std::mutex> lk(targetsMx_);
        w.u16(uint16_t(targets_.size()));
        for (const auto& t : targets_) {
            w.str(utf8(t.label));
            w.i32(t.rect.left); w.i32(t.rect.top); w.i32(t.rect.right); w.i32(t.rect.bottom);
            w.i32(t.monitorIndex);
        }
        w.u16(uint16_t(targetIndex_.load()));
        w.u16(uint16_t(fps_.load()));
        uint32_t flags = proto::SF_FILES | proto::SF_FILE_ACK | proto::SF_SET_FPS;
        if (server_->clipboard_.load()) flags |= proto::SF_CLIPBOARD;
        if (clientCaps_ & proto::CAP_H264) flags |= proto::SF_H264;
        if (server_->hevc_.load()) flags |= proto::SF_HEVC;
        w.u32(flags);
        w.u16(uint16_t(proto::kTileSize));
        return channel_.sendMsg(proto::MSG_SESSION_INFO, w.vec());
    }

    // Follows resolution changes and monitors being switched off or plugged in during the session.
    void checkMonitors() {
        std::vector<CaptureTarget> fresh;
        int initial = 0;
        server_->refreshTargets(fresh, initial);
        if (fresh.empty()) return;
        std::wstring label;
        {
            std::lock_guard<std::mutex> lk(targetsMx_);
            if (sameTargets(fresh, targets_)) return;
            const int cur = std::clamp(targetIndex_.load(), 0, int(targets_.size()) - 1);
            const CaptureTarget old = targets_[size_t(cur)];
            int next = std::clamp(initial, 0, int(fresh.size()) - 1);
            for (size_t i = 0; i < fresh.size(); ++i) {
                if (fresh[i].device == old.device && (fresh[i].monitorIndex == -1) == (old.monitorIndex == -1)) { next = int(i); break; }
            }
            targets_ = std::move(fresh);
            targetIndex_ = next;
            label = targets_[size_t(next)].label;
            ++targetsGen_;
        }
        log(0, L"Monitores alterados; capturando agora: " + label);
        sendSessionInfo();
    }

    void sendCursorIfChanged() {
        CursorShape c;
        if (!pollCursorShape(lastCursor_, haveCursor_, c)) return;
        net::ByteWriter w;
        w.u8(c.kind);
        if (c.kind == proto::CURSOR_SYSTEM) {
            w.u16(c.systemId);
        } else if (c.kind == proto::CURSOR_CUSTOM) {
            w.u16(uint16_t(c.w)); w.u16(uint16_t(c.h)); w.u16(uint16_t(c.hotX)); w.u16(uint16_t(c.hotY));
            w.bytes(c.bgra.data(), c.bgra.size());
        }
        channel_.sendMsg(proto::MSG_CURSOR, w.vec());
    }

    RECT currentTargetRect() const {
        std::lock_guard<std::mutex> lk(targetsMx_);
        int idx = targetIndex_.load();
        if (idx < 0 || idx >= int(targets_.size())) idx = 0;
        return targets_[idx].rect;
    }

    void rxLoop() {
        while (alive_) {
            uint16_t type = 0;
            std::vector<uint8_t> payload;
            if (!channel_.recvMsg(type, payload)) break;
            if (!handleMessage(type, payload)) break;
        }
    }

    bool handleMessage(uint16_t type, std::vector<uint8_t>& payload) {
        net::ByteReader r(payload);
        switch (type) {
            case proto::MSG_MOUSE: {
                uint8_t action = 0, button = 0;
                int32_t data = 0;
                uint16_t nx = 0, ny = 0;
                if (!r.u8(action) || !r.u8(button) || !r.i32(data) || !r.u16(nx) || !r.u16(ny)) return false;
                RECT tr = currentTargetRect();
                desktop::sync();
                input::injectMouse(action, button, data, nx, ny, tr);
                lastNx_ = nx; lastNy_ = ny; haveLastPos_ = true;
                if (action == proto::MOUSE_DOWN) {
                    if (button < 8) pressedButtons_ |= (1u << button);
                } else if (action == proto::MOUSE_UP) {
                    if (button < 8) pressedButtons_ &= ~(1u << button);
                }
                return true;
            }
            case proto::MSG_KEY: {
                uint16_t vk = 0, scan = 0;
                uint32_t flags = 0;
                if (!r.u16(vk) || !r.u16(scan) || !r.u32(flags)) return false;
                bool down = (flags & proto::KEY_DOWN) != 0;
                desktop::sync();
                if (!input::injectKey(vk, scan, flags)) {
                    // Retry once using MapVirtualKey when the client did not supply a scan code.
                    if (vk != 0) {
                        scan = uint16_t(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
                        input::injectKey(vk, scan, flags);
                    }
                }
                if (down) pressedKeys_[vk] = PressedKey{ scan, flags };
                else pressedKeys_.erase(vk);
                return true;
            }
            case proto::MSG_CLIPBOARD: {
                if (payload.size() > proto::kMaxClipboard || !server_->clipboard_.load()) return true;
                ServerEvent ev;
                ev.type = ServerEventType::IncomingClipboard;
                ev.text = wide(std::string(reinterpret_cast<const char*>(payload.data()), payload.size()));
                server_->postEvent(std::move(ev));
                return true;
            }
            case proto::MSG_REQUEST_TARGET: {
                uint16_t idx = 0;
                if (!r.u16(idx)) return false;
                if (idx < targetCount() && idx != targetIndex_.load()) {
                    targetIndex_ = idx;
                    forceFull_ = true;
                    ServerEvent ev;
                    ev.type = ServerEventType::TargetChanged;
                    ev.text = targetLabel(idx);
                    ev.cur = idx;
                    server_->postEvent(std::move(ev));
                }
                return true;
            }
            case proto::MSG_REQUEST_FPS: {
                uint16_t v = 0;
                if (!r.u16(v)) return false;
                const int f = std::clamp<int>(v, 5, 60);
                if (fps_.exchange(f) != f) log(0, L"Taxa de quadros desta sessão alterada pelo cliente: " + std::to_wstring(f) + L" fps.");
                sendSessionInfo();
                return true;
            }
            case proto::MSG_FILE_OFFER:
            case proto::MSG_FILE_CHUNK:
            case proto::MSG_FILE_END:
                fileLane_.push(type, std::move(payload));
                return true;
            case proto::MSG_FILE_ACK:
                window_.onAck();
                return true;
            case proto::MSG_FILE_ACCEPT: {
                uint32_t id = 0; uint8_t status = 1;
                if (!r.u32(id) || !r.u8(status)) return false;
                std::lock_guard<std::mutex> lk(outMx_);
                for (auto& job : outQueue_) {
                    if (job->id == id) { job->accept = (status == 0) ? 1 : 2; break; }
                }
                outCv_.notify_all();
                return true;
            }
            case proto::MSG_PING:
                channel_.sendMsg(proto::MSG_PONG, payload);
                return true;
            case proto::MSG_PONG: {
                uint64_t ts = 0;
                if (payload.size() >= 8) {
                    for (int i = 0; i < 8; ++i) ts |= uint64_t(payload[i]) << (i * 8);
                    uint64_t now = net::nowMs();
                    if (now >= ts && now - ts < 60000) rttMs_ = int(now - ts);
                }
                return true;
            }
            case proto::MSG_FRAME_ACK: {
                uint32_t id = 0;
                if (!r.u32(id)) return false;
                onFrameAck(id);
                return true;
            }
            case proto::MSG_REQUEST_KEYFRAME:
                if (uint8_t kf = 0; r.u8(kf) && (kf & proto::KEYFRAME_NO_HEVC) && !clientRefusedHevc_.exchange(true))
                    log(2, L"O outro computador não conseguiu mostrar o vídeo H.265; usando H.264.");
                forceFull_ = true;
                return true;
            case proto::MSG_SAS:
                if (input::sendSas()) {
                    log(0, L"Ctrl+Alt+Del enviado a pedido do cliente.");
                } else {
                    log(2, L"Ctrl+Alt+Del pedido pelo cliente, mas o Windows não permite neste modo.");
                    std::string t = utf8(L"O Windows remoto não permite Ctrl+Alt+Del por aqui. Para o Gerenciador de Tarefas, use Ctrl+Shift+Esc.");
                    channel_.sendMsg(proto::MSG_NOTIFY, reinterpret_cast<const uint8_t*>(t.data()), uint32_t(t.size()));
                }
                return true;
            case proto::MSG_DISCONNECT:
                return false;
            default:
                return true;
        }
    }

    // Runs on the file thread; incoming_ is only touched there while the session is active.
    void handleFileMessage(uint16_t type, std::vector<uint8_t>& payload) {
        net::ByteReader r(payload);
        uint32_t id = 0;
        bool ok = r.u32(id);
        std::optional<desktop::UserScope> user; // chunks go to a file that is already open
        if (type != proto::MSG_FILE_CHUNK) user.emplace();
        if (type == proto::MSG_FILE_OFFER) {
            uint64_t size = 0;
            std::string nameUtf8;
            ok = ok && r.u64(size) && r.str(nameUtf8, 1024);
            if (ok && !user->ok()) {
                sendFileAccept(id, 1);
                log(2, L"Arquivo recusado: ninguém fez login neste computador.");
            } else if (ok) {
                handleIncomingOffer(id, size, nameUtf8, user->token());
            }
        } else if (type == proto::MSG_FILE_CHUNK) {
            uint32_t len = 0;
            ok = ok && r.u32(len) && r.remaining() >= len;
            if (ok) handleIncomingChunk(id, payload.data() + (payload.size() - r.remaining()), len);
            if (clientCaps_ & proto::CAP_FILE_ACK) {
                net::ByteWriter w;
                w.u32(id);
                channel_.sendMsg(proto::MSG_FILE_ACK, w.vec());
            }
        } else if (ok) {
            handleIncomingEnd(id, user->ok());
        }
        if (!ok) ::shutdown(sock_, SD_BOTH); // malformed message: ends the session
    }

    void fileSendLoop() {
        while (alive_) {
            if (pumpOutgoing()) continue;
            std::unique_lock<std::mutex> lk(outMx_);
            outCv_.wait_for(lk, std::chrono::milliseconds(200));
        }
    }

    void releaseInputs() {
        desktop::sync();
        RECT tr = currentTargetRect();
        if (pressedButtons_ && haveLastPos_) {
            for (int b = 0; b < 8; ++b) {
                if (pressedButtons_ & (1u << b)) input::injectMouse(proto::MOUSE_UP, uint8_t(b), 0, lastNx_, lastNy_, tr);
            }
        }
        pressedButtons_ = 0;
        for (auto& kv : pressedKeys_) {
            input::injectKey(kv.first, kv.second.scan, kv.second.flags & proto::KEY_EXTENDED);
        }
        pressedKeys_.clear();
    }

    void handleIncomingOffer(uint32_t id, uint64_t size, const std::string& nameUtf8, HANDLE userToken) {
        if (size > (1ull << 42) || incoming_.count(id)) { sendFileAccept(id, 1); return; }
        std::wstring name = sanitizeFileName(wide(nameUtf8));
        std::wstring dir = getReceivedDir(userToken);
        std::wstring finalPath = makeUniquePath(dir, name);
        std::wstring partPath = finalPath + L".part";
        HANDLE h = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            sendFileAccept(id, 1);
            log(3, L"Não foi possível criar o arquivo para receber: " + name);
            return;
        }
        auto& st = incoming_[id];
        st.id = id; st.name = name; st.finalPath = finalPath; st.partPath = partPath;
        st.size = size; st.received = 0; st.file = h; st.error = false; st.lastNotify = 0;
        sendFileAccept(id, 0);
        ServerEvent ev;
        ev.type = ServerEventType::Transfer;
        ev.direction = 1;
        ev.text = name;
        ev.detail = finalPath;
        ev.total = size;
        ev.cur = 0;
        server_->postEvent(std::move(ev));
    }

    void sendFileAccept(uint32_t id, uint8_t status) {
        net::ByteWriter w;
        w.u32(id); w.u8(status);
        channel_.sendMsg(proto::MSG_FILE_ACCEPT, w.vec());
    }

    void handleIncomingChunk(uint32_t id, const uint8_t* data, uint32_t len) {
        auto it = incoming_.find(id);
        if (it == incoming_.end()) return;
        IncomingFileState& st = it->second;
        if (st.error) return;
        if (st.received + len > st.size) {
            st.error = true;
            return;
        }
        DWORD written = 0;
        if (len > 0 && (!WriteFile(st.file, data, len, &written, nullptr) || written != len)) {
            st.error = true;
            return;
        }
        st.received += len;
        uint64_t now = net::nowMs();
        if (now - st.lastNotify >= 120) {
            st.lastNotify = now;
            ServerEvent ev;
            ev.type = ServerEventType::Transfer;
            ev.direction = 1;
            ev.text = st.name;
            ev.detail = st.finalPath;
            ev.total = st.size;
            ev.cur = st.received;
            server_->postEvent(std::move(ev));
        }
    }

    // haveUser is false when the user logged off meanwhile: the service agent then leaves the .part file alone.
    void handleIncomingEnd(uint32_t id, bool haveUser) {
        auto it = incoming_.find(id);
        if (it == incoming_.end()) return;
        IncomingFileState st = it->second;
        incoming_.erase(it);
        if (st.file != INVALID_HANDLE_VALUE) { CloseHandle(st.file); st.file = INVALID_HANDLE_VALUE; }
        bool ok = haveUser && !st.error && st.received == st.size;
        if (ok) {
            if (!MoveFileExW(st.partPath.c_str(), st.finalPath.c_str(), 0)) ok = false;
        }
        if (!ok && haveUser) {
            DeleteFileW(st.partPath.c_str());
        }
        ServerEvent ev;
        ev.type = ServerEventType::Transfer;
        ev.direction = 1;
        ev.text = st.name;
        ev.detail = ok ? st.finalPath : L"Falha ao receber o arquivo.";
        ev.total = st.size;
        ev.cur = ok ? st.size : st.received;
        ev.done = true;
        ev.failed = !ok;
        server_->postEvent(std::move(ev));
        log(ok ? 1 : 3, ok ? (L"Arquivo recebido: " + st.name) : (L"Falha ao receber o arquivo: " + st.name));
    }

    void cleanupTransfers() {
        if (!incoming_.empty()) {
            desktop::UserScope user;
            for (auto& kv : incoming_) {
                if (kv.second.file != INVALID_HANDLE_VALUE) CloseHandle(kv.second.file);
                if (user.ok()) DeleteFileW(kv.second.partPath.c_str());
            }
            incoming_.clear();
        }
        std::lock_guard<std::mutex> lk(outMx_);
        for (auto& job : outQueue_) {
            if (job->file != INVALID_HANDLE_VALUE) { CloseHandle(job->file); job->file = INVALID_HANDLE_VALUE; }
        }
        outQueue_.clear();
    }

    void popFrontJob(const std::shared_ptr<OutJob>& job) {
        std::lock_guard<std::mutex> lk(outMx_);
        if (!outQueue_.empty() && outQueue_.front() == job) outQueue_.pop_front();
    }

    // Sends accepted files until the queue is empty or waits for the client. Runs on the file send thread.
    bool pumpOutgoing() {
        bool activity = false;
        while (alive_) {
            std::shared_ptr<OutJob> job;
            {
                std::lock_guard<std::mutex> lk(outMx_);
                if (outQueue_.empty()) break;
                job = outQueue_.front();
            }
            int st = job->accept.load();
            if (st == 0) break;
            if (st == 2) {
                popFrontJob(job);
                ServerEvent ev;
                ev.type = ServerEventType::Transfer;
                ev.direction = 2;
                ev.text = job->name;
                ev.detail = L"O computador remoto recusou o arquivo.";
                ev.done = true; ev.failed = true;
                server_->postEvent(std::move(ev));
                activity = true;
                continue;
            }
            if (job->file == INVALID_HANDLE_VALUE) {
                job->file = CreateFileW(job->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (job->file == INVALID_HANDLE_VALUE) {
                    popFrontJob(job);
                    ServerEvent ev;
                    ev.type = ServerEventType::Transfer; ev.direction = 2; ev.text = job->name;
                    ev.detail = L"Não foi possível abrir o arquivo."; ev.done = true; ev.failed = true;
                    server_->postEvent(std::move(ev));
                    activity = true;
                    continue;
                }
            }
            const DWORD want = DWORD(window_.chunkSize());
            chunkBuf_.resize(want);
            DWORD got = 0;
            BOOL readOk = ReadFile(job->file, chunkBuf_.data(), want, &got, nullptr);
            if (!readOk) {
                CloseHandle(job->file); job->file = INVALID_HANDLE_VALUE;
                popFrontJob(job);
                ServerEvent ev;
                ev.type = ServerEventType::Transfer; ev.direction = 2; ev.text = job->name;
                ev.detail = L"Erro de leitura do arquivo."; ev.done = true; ev.failed = true;
                server_->postEvent(std::move(ev));
                activity = true;
                continue;
            }
            if (got == 0) {
                CloseHandle(job->file); job->file = INVALID_HANDLE_VALUE;
                bool good = (job->sent == job->size);
                if (good) {
                    net::ByteWriter endW; endW.u32(job->id);
                    channel_.sendMsg(proto::MSG_FILE_END, endW.vec());
                }
                popFrontJob(job);
                ServerEvent ev;
                ev.type = ServerEventType::Transfer; ev.direction = 2; ev.text = job->name;
                ev.detail = good ? L"Arquivo enviado." : L"O arquivo mudou durante o envio.";
                ev.cur = job->sent; ev.total = job->size; ev.done = true; ev.failed = !good;
                server_->postEvent(std::move(ev));
                activity = true;
                continue;
            }
            net::ByteWriter w;
            w.reserve(8 + got);
            w.u32(job->id); w.u32(got); w.bytes(chunkBuf_.data(), got);
            if (!window_.acquire(got, alive_)) return activity;
            if (!channel_.sendMsg(proto::MSG_FILE_CHUNK, w.vec())) {
                alive_ = false;
                ::shutdown(sock_, SD_BOTH);
                return activity;
            }
            job->sent += got;
            activity = true;
            uint64_t now = net::nowMs();
            if (now - job->lastNotify >= 120) {
                job->lastNotify = now;
                ServerEvent ev;
                ev.type = ServerEventType::Transfer; ev.direction = 2; ev.text = job->name;
                ev.cur = job->sent; ev.total = job->size;
                server_->postEvent(std::move(ev));
            }
        }
        return activity;
    }

    struct EncodedTile {
        uint16_t x = 0, y = 0, w = 0, h = 0;
        uint8_t codec = proto::TILE_RAW;
        std::vector<uint8_t> data;
    };

    // Called on the rx thread when the client confirms receipt of an H.264 frame (TCP keeps acks in order).
    void onFrameAck(uint32_t id) {
        uint64_t now = net::nowUs();
        std::lock_guard<std::mutex> lk(ackMx_);
        while (!unacked_.empty()) {
            SentFrame f = unacked_.front();
            if (int32_t(f.id - id) > 0) break;
            unacked_.pop_front();
            if (f.exact) { exactWindow_.onAck(); continue; }
            if (f.id == id) {
                ackDelaySumUs_ += now - f.sentUs;
                ++ackCount_;
                break;
            }
        }
    }

    void captureLoop() {
        ScreenCapturer cap;
        const int TS = proto::kTileSize;
        int appliedTarget = -2;
        uint32_t appliedGen = 0;
        uint64_t lastMonitorCheck = net::nowMs(), lastCursorCheck = 0, lastDesktopCheck = 0;
        int tileCols = 0, tileRows = 0;
        std::vector<uint64_t> prevHash;
        std::vector<int> dirty;
        std::vector<EncodedTile> encoded;
        EncodedTile seqTile;
        std::vector<uint8_t> tileRaw, tileComp;
        int curH = 0;
        tileRaw.reserve(TS * TS * 4);
        tileComp.resize(lz4MaxCompressedSize(TS * TS * 4) + 64);
        uint32_t frameId = 0;
        uint64_t nextFrameUs = net::nowUs();
        int seenFps = fps_, encFps = 0; // encFps: what enc was created for
        uint64_t frameIntervalUs = 1000000ull / uint64_t(seenFps);
        uint64_t lastPing = 0;
        int capFailCount = 0;
        bool profile = GetEnvironmentVariableW(L"LINCEDESK_PROFILE", nullptr, 0) > 0;
        uint64_t profStart = net::nowUs(), profGrab = 0, profHash = 0, profSend = 0, profFrames = 0;
        std::atomic<uint64_t> profTiles{0}, profBytes{0}, profEnc{0}, profNet{0}; // the encoder thread adds to these
        std::wstring lastBackend;
        unsigned hwThreads = std::thread::hardware_concurrency();
        if (hwThreads == 0) hwThreads = 2;
        const int maxEncodeThreads = int(std::min<unsigned>(4u, hwThreads));

        auto encodeTile = [&](int idx, const uint8_t* src, int w, std::vector<uint8_t>& rawBuf, std::vector<uint8_t>& compBuf, EncodedTile& out) {
            int tx = idx % tileCols, ty = idx / tileCols;
            int px = tx * TS, py = ty * TS;
            int tw = std::min(TS, w - px), th = std::min(TS, curH - py);
            rawBuf.resize(size_t(tw) * th * 4);
            for (int row = 0; row < th; ++row) {
                memcpy(rawBuf.data() + size_t(row) * tw * 4,
                       src + (size_t(py + row) * w + px) * 4, size_t(tw) * 4);
            }
            size_t rawSize = rawBuf.size();
            size_t compSize = lz4Compress(rawBuf.data(), rawSize, compBuf.data(), compBuf.size());
            out.x = uint16_t(px); out.y = uint16_t(py); out.w = uint16_t(tw); out.h = uint16_t(th);
            if (compSize > 0 && compSize < rawSize) {
                out.codec = proto::TILE_LZ4;
                out.data.assign(compBuf.data(), compBuf.data() + compSize);
            } else {
                out.codec = proto::TILE_RAW;
                out.data.assign(rawBuf.begin(), rawBuf.end());
            }
        };

        // ---------------- H.264 with congestion-controlled bitrate ----------------
        const bool clientH264 = (clientCaps_ & proto::CAP_H264) != 0;
        h264::Encoder enc;
        Lane encLane; // the only thread that uses enc
        bool seenGpu = server_->gpuEncode_.load(), seenNative = server_->nativeRes_.load(), seenSharp = server_->sharp_.load();
        bool seenHevc = server_->hevc_.load();
        std::atomic<bool> hevcFailed{false}; // the lane sets it too
        auto wantHevc = [&] {
            return server_->hevc_.load() && (clientCaps_ & proto::CAP_HEVC) && !hevcFailed && !clientRefusedHevc_;
        };
        bool encGpu = false; // what the user asked for when enc was created
        bool h264Active = false, h264Failed = false, haveEncoded = false;
        int bitrateKbps = 0;
        const int minKbps = 400;
        int maxKbps = 8000;
        uint64_t lastFrameHash = 0, lastEncodeUs = 0;
        int refinesLeft = 0;
        uint32_t h264FrameId = 0;
        std::vector<uint8_t> au;
        bool lastH264Key = false;
        uint64_t ctlWindowStartUs = net::nowUs(), ctlBytes = 0, lastDecreaseUs = 0;
        // Lowest delay of the current and the previous 10 s, so a standing queue is not mistaken for the normal delay.
        uint64_t baseDelayUs = UINT64_MAX, baseNowUs = UINT64_MAX, basePrevUs = UINT64_MAX, baseResetUs = net::nowUs();
        int slowWindows = 0; // half seconds in a row with a queue

        // Only the stream is downscaled: capture, input mapping (normalized coordinates) and the remote desktop stay native.
        int kMaxStreamW = 1920, kMaxStreamH = 1080;
        {
            // Optional override, e.g. LINCEDESK_STREAM_MAX=1280x720 (lower = less data).
            wchar_t ev[32] = {};
            int mw = 0, mh = 0;
            if (GetEnvironmentVariableW(L"LINCEDESK_STREAM_MAX", ev, 32) > 0 && swscanf(ev, L"%dx%d", &mw, &mh) == 2 &&
                mw >= 320 && mh >= 240 && mw <= 8192 && mh <= 8192) {
                kMaxStreamW = mw;
                kMaxStreamH = mh;
            }
        }
        FastScaler streamScaler;
        std::vector<uint8_t> scaledFrame;
        // Largest picture Windows' own H.264 encoder and decoder take.
        constexpr int kNativeMaxW = 4096, kNativeMaxH = 2304;
        bool nativeFailed = false;
        auto streamSize = [&](int w, int h, int& sw, int& sh) {
            const bool native = server_->nativeRes_.load() && !nativeFailed;
            const int maxW = native ? std::max(kMaxStreamW, kNativeMaxW) : kMaxStreamW;
            const int maxH = native ? std::max(kMaxStreamH, kNativeMaxH) : kMaxStreamH;
            sw = w; sh = h;
            if (w > maxW || h > maxH) {
                double s = std::min(double(maxW) / w, double(maxH) / h);
                sw = std::max(16, int(w * s) & ~1);
                sh = std::max(16, int(h * s) & ~1);
            }
        };

        auto setupEncoder = [&](int srcW, int srcH) -> bool {
            int w = 0, h = 0;
            streamSize(srcW, srcH, w, h);
            const bool larger = w > kMaxStreamW || h > kMaxStreamH;
            double px = double(w) * double(h);
            // Same budget at any rate up to 60: choosing fewer frames buys detail in each one.
            // H.265 needs about a third less for the same picture; without a lower ceiling it would just use the same network.
            auto setBudget = [&](bool hevc) { maxKbps = std::clamp(int(px * 60 * (hevc ? 0.13 : 0.2) / 1000.0), 4000, hevc ? 20000 : 30000); };
            setBudget(wantHevc());
            encFps = fps_;
            if (bitrateKbps == 0) bitrateKbps = std::min(maxKbps, 8000); // LAN-friendly start; the controller backs off quickly if needed
            bitrateKbps = std::clamp(bitrateKbps, minKbps, maxKbps);
            std::wstring err;
            encGpu = server_->gpuEncode_.load();
            bool ok = false;
            if (wantHevc()) {
                encLane.run([&] { ok = enc.init(w, h, encFps, bitrateKbps, err, true, h264::Codec::HEVC); });
                if (!ok) {
                    log(2, L"H.265 não disponível neste computador (" + err + L"); usando H.264.");
                    hevcFailed = true;
                    setBudget(false);
                    err.clear();
                }
            }
            if (!ok) encLane.run([&] { ok = enc.init(w, h, encFps, bitrateKbps, err, encGpu); });
            if (!ok && larger) {
                log(2, L"O codificador não aceitou a resolução nativa (" + err + L"); transmitindo em até " +
                       std::to_wstring(kMaxStreamW) + L"x" + std::to_wstring(kMaxStreamH) + L".");
                nativeFailed = true;
                streamSize(srcW, srcH, w, h);
                encLane.run([&] { ok = enc.init(w, h, encFps, bitrateKbps, err, encGpu); });
            }
            if (!ok) {
                log(2, L"H.264 indisponível neste computador (" + err + L"); usando o modo compatível (LZ4).");
                h264Failed = true;
                h264Active = false;
                forceFull_ = true;
                return false;
            }
            haveEncoded = false;
            std::wstring scaleNote = (w != srcW || h != srcH)
                ? L" a partir da tela de " + std::to_wstring(srcW) + L"x" + std::to_wstring(srcH) : L"";
            const bool hevc = enc.codec() == h264::Codec::HEVC;
            if (encGpu && !enc.hardware())
                log(2, L"A placa de vídeo não pôde codificar nesta resolução e taxa de quadros; usando o processador.");
            log(0, std::wstring(L"Vídeo: ") + (hevc ? L"H.265" : L"H.264") + L" via " + enc.name() + L" (" + std::to_wstring(w) + L"x" + std::to_wstring(h) + scaleNote +
                   L", " + std::to_wstring(bitrateKbps) + L" kbps iniciais, ajuste automático até " + std::to_wstring(maxKbps) + L" kbps).");
            return true;
        };

        // The encoder lives on its own thread, so the next picture is captured and compared while this one is encoded.
        // enc, au, ctlBytes, h264FrameId and lastH264Key are the lane's until syncVideo().
        std::vector<uint8_t> nv12;
        auto encodeAndSend = [&](int w, int h, int tgt, bool key, const std::vector<uint8_t>& keepBits) {
            bool isKey = false;
            const uint64_t pE0 = profile ? net::nowUs() : 0;
            const bool encodedOk = enc.encodeNv12(nv12, key, au, isKey);
            if (profile) profEnc += net::nowUs() - pE0;
            if (!encodedOk) {
                if (enc.codec() == h264::Codec::HEVC) {
                    log(2, L"Falha no codificador H.265; usando H.264.");
                    hevcFailed = true;
                } else {
                    log(2, L"Falha no codificador H.264; reiniciando o codificador.");
                }
                enc.shutdown();
                forceFull_ = true;
                return;
            }
            if (au.empty()) return;
            const bool keep = !isKey && !keepBits.empty();
            net::ByteWriter fw;
            fw.reserve(au.size() + 32 + keepBits.size());
            uint32_t id = h264FrameId++;
            fw.u32(id);
            fw.u32(uint32_t(w)); fw.u32(uint32_t(h));
            fw.u32(uint32_t(enc.codedWidth())); fw.u32(uint32_t(enc.codedHeight()));
            fw.u16(uint16_t(tgt));
            fw.u8(uint8_t((isKey ? proto::H264_KEY : 0) | (keep ? proto::H264_KEEP : 0) | (enc.codec() == h264::Codec::HEVC ? proto::H264_HEVC : 0)));
            fw.u8(0);
            if (keep) fw.bytes(keepBits.data(), keepBits.size());
            fw.bytes(au.data(), au.size());
            {
                std::lock_guard<std::mutex> lk(ackMx_);
                unacked_.push_back(SentFrame{ id, net::nowUs() });
            }
            const uint64_t pN0 = profile ? net::nowUs() : 0;
            const bool sentOk = channel_.sendMsg(proto::MSG_VIDEO_H264, fw.vec());
            if (profile) profNet += net::nowUs() - pN0;
            if (!sentOk) {
                log(3, L"Falha ao enviar quadro de vídeo ao cliente; encerrando sessão.");
                alive_ = false;
                ::shutdown(sock_, SD_BOTH);
                return;
            }
            ctlBytes += fw.size();
            if (profile) { profBytes += fw.size(); ++profTiles; }
            lastH264Key = isKey;
        };
        // Declared after everything encodeAndSend uses, so however the loop ends the last job finishes before that goes away.
        struct LaneGuard {
            Lane& lane;
            h264::Encoder& enc;
            ~LaneGuard() { lane.run([this] { enc.shutdown(); }); } // COM was entered on that thread
        } laneGuard{ encLane, enc };

        // Returns false only when the connection failed; the encoding itself goes on in the background.
        auto sendH264 = [&](const uint8_t* src, int srcW, int srcH, int tgt, bool key, const std::vector<uint8_t>* keep = nullptr) -> bool {
            encLane.wait();
            if (!alive_) return false;
            int w = 0, h = 0;
            streamSize(srcW, srcH, w, h);
            if (!enc.ready() || enc.width() != w || enc.height() != h || encGpu != server_->gpuEncode_.load() || encFps != fps_ ||
                (enc.codec() == h264::Codec::HEVC) != wantHevc()) {
                if (!setupEncoder(srcW, srcH)) return true; // switched to the compatible mode
                streamSize(srcW, srcH, w, h);
                key = true;
            }
            if (w != srcW || h != srcH) {
                scaledFrame.resize(size_t(w) * h * 4);
                streamScaler.resize(src, srcW, srcH, scaledFrame.data(), w, h);
                src = scaledFrame.data();
                keep = nullptr;
            }
            enc.convert(src, w * 4, nv12);
            lastEncodeUs = net::nowUs();
            encLane.post([&encodeAndSend, w, h, tgt, key, bits = keep && !key ? *keep : std::vector<uint8_t>()] {
                encodeAndSend(w, h, tgt, key, bits);
            });
            return true;
        };

        // ---------------- Exact picture (CAD, text) ----------------
        // H.264 halves the color resolution, which smears thin colored lines. So tiles that changed little or stopped
        // changing are sent lossless, and video covers only what is really moving.
        constexpr uint64_t kSettleUs = 120000;         // a tile this long without changes is worth sending exactly
        constexpr size_t kMaxExactBytes = 192 * 1024;  // per message, so input and video never wait long behind it
        struct TileState {
            uint64_t hash = 0, changedUs = 0;
            bool exact = false;
            bool known = false; // the client shows what sentPic holds for this tile
        };
        std::vector<TileState> tiles;
        std::vector<uint64_t> freshHash;
        std::vector<int> changed, batch;
        std::vector<EncodedTile> exactTiles;
        std::vector<uint8_t> keepMask;
        std::vector<uint8_t> sentPic; // pixels last sent losslessly; changes to them travel as a difference (thin moving lines cost little)
        int exW = 0, exH = 0;
        size_t inexact = 0;
        size_t gaveUpAt = 0;      // tiles in the last change that was too large to send exactly
        int gaveUpFrames = 0;
        const uint8_t* exPic = nullptr; // picture described by tiles
        const bool clientXor = (clientCaps_ & proto::CAP_TILE_XOR) != 0;
        const bool clientExact = clientH264 && (clientCaps_ & proto::CAP_EXACT) != 0;

        auto encodeBatch = [&](const std::vector<int>& list, int cols) {
            exactTiles.resize(list.size());
            const int T = std::clamp(int(list.size() / 6), 1, maxEncodeThreads);
            const size_t chunk = (list.size() + size_t(T) - 1) / size_t(T);
            tileCols = cols; // encodeTile's grid
            curH = exH;
            WorkPool::instance().run(T, [&](int t) {
                std::vector<uint8_t> raw, comp(lz4MaxCompressedSize(TS * TS * 4) + 64);
                for (size_t i = size_t(t) * chunk; i < std::min(list.size(), size_t(t + 1) * chunk); ++i) {
                    EncodedTile& out = exactTiles[i];
                    size_t diffSize = 0;
                    if (clientXor && tiles[size_t(list[i])].known) {
                        const int x = list[i] % cols * TS, y = list[i] / cols * TS;
                        const int w = std::min(TS, exW - x), h = std::min(TS, exH - y);
                        const size_t row = size_t(w) * 4;
                        raw.resize(row * h);
                        for (int r = 0; r < h; ++r) {
                            const size_t at = (size_t(y + r) * exW + x) * 4;
                            memcpy(raw.data() + r * row, exPic + at, row);
                            xorBytes(raw.data() + r * row, sentPic.data() + at, row);
                        }
                        diffSize = lz4Compress(raw.data(), raw.size(), comp.data(), comp.size());
                        if (diffSize >= raw.size()) diffSize = 0;
                        if (diffSize > 0) {
                            out.x = uint16_t(x); out.y = uint16_t(y); out.w = uint16_t(w); out.h = uint16_t(h);
                            out.codec = proto::TILE_XOR_LZ4;
                            out.data.assign(comp.data(), comp.data() + diffSize);
                            if (diffSize <= 1024) continue;
                        }
                    }
                    if (diffSize == 0) {
                        encodeTile(list[i], exPic, exW, raw, comp, out);
                    } else { // content replaced rather than touched: the tile itself may be smaller
                        EncodedTile whole;
                        encodeTile(list[i], exPic, exW, raw, comp, whole);
                        if (whole.data.size() < diffSize) out = std::move(whole);
                    }
                }
            });
        };

        // Sends exactTiles[0 .. count) = list[0 .. count) when the link has room. Returns false when the connection failed.
        auto sendExact = [&](const std::vector<int>& list, size_t count, int tgt, bool& sent) -> bool {
            sent = false;
            net::ByteWriter fw;
            size_t bytes = 16;
            for (size_t i = 0; i < count; ++i) bytes += 14 + exactTiles[i].data.size();
            if (!exactWindow_.tryAcquire(bytes)) return true;
            fw.reserve(bytes);
            const uint32_t id = h264FrameId++;
            fw.u32(id); fw.u32(uint32_t(exW)); fw.u32(uint32_t(exH)); fw.u16(uint16_t(tgt)); fw.u16(uint16_t(count));
            for (size_t i = 0; i < count; ++i) {
                const EncodedTile& t = exactTiles[i];
                fw.u16(t.x); fw.u16(t.y); fw.u16(t.w); fw.u16(t.h);
                fw.u8(t.codec); fw.u8(0); fw.u32(uint32_t(t.data.size()));
                fw.bytes(t.data.data(), t.data.size());
            }
            {
                std::lock_guard<std::mutex> lk(ackMx_);
                unacked_.push_back(SentFrame{ id, net::nowUs(), true });
            }
            if (!channel_.sendMsg(proto::MSG_EXACT_TILES, fw.vec())) {
                log(3, L"Falha ao enviar imagem ao cliente; encerrando sessão.");
                alive_ = false;
                ::shutdown(sock_, SD_BOTH);
                return false;
            }
            for (size_t i = 0; i < count; ++i) {
                TileState& s = tiles[size_t(list[i])];
                if (!s.exact) { s.exact = true; --inexact; }
                if (!clientXor) continue;
                const EncodedTile& t = exactTiles[i];
                for (int r = 0; r < t.h; ++r) {
                    const size_t at = (size_t(t.y + r) * exW + t.x) * 4;
                    memcpy(sentPic.data() + at, exPic + at, size_t(t.w) * 4);
                }
                s.known = true;
            }
            if (profile) { profBytes += fw.size(); ++profTiles; }
            sent = true;
            return true;
        };

        // Waits for the video frame in flight: exact tiles and video must go out in order. False when the connection failed.
        auto syncVideo = [&]() -> bool {
            encLane.wait();
            if (lastH264Key) { // a key frame replaced the whole picture on the other side
                lastH264Key = false;
                for (TileState& t : tiles) t.exact = t.known = false;
                inexact = tiles.size();
            }
            return alive_.load();
        };

        // Sharpens tiles that stopped changing, a bit per frame.
        auto settle = [&](int tgt) -> bool {
            if (!syncVideo()) return false;
            if (inexact == 0 || !exPic) return true;
            // Restarting the capture (UAC, mode change) replaces or clears its buffer before a new image arrives.
            if (exPic != scaledFrame.data() && exPic != cap.data()) { exPic = nullptr; return true; }
            const size_t room = std::min(exactWindow_.room(), kMaxExactBytes);
            if (room < 16 * 1024) return true;
            const uint64_t now = net::nowUs();
            batch.clear();
            const int cols = (exW + TS - 1) / TS;
            for (size_t i = 0; i < tiles.size() && batch.size() < 256; ++i) {
                if (tiles[i].exact || now - tiles[i].changedUs < kSettleUs) continue;
                const int x = int(i) % cols * TS, y = int(i) / cols * TS;
                if (hashTile(exPic + (size_t(y) * exW + x) * 4, exW * 4, std::min(TS, exW - x), std::min(TS, exH - y)) == tiles[i].hash)
                    batch.push_back(int(i));
            }
            if (batch.empty()) return true;
            encodeBatch(batch, cols);
            size_t n = 0, bytes = 16;
            while (n < batch.size() && (n == 0 || bytes + 14 + exactTiles[n].data.size() <= room)) bytes += 14 + exactTiles[n++].data.size();
            bool sent = false;
            return sendExact(batch, n, tgt, sent);
        };

        // One changed screen image in exact mode. Returns false only when the connection failed.
        auto sendSharp = [&](const uint8_t* src, int srcW, int srcH, int tgt, bool key) -> bool {
            int w = 0, h = 0;
            streamSize(srcW, srcH, w, h);
            if (w != srcW || h != srcH) {
                scaledFrame.resize(size_t(w) * h * 4);
                streamScaler.resize(src, srcW, srcH, scaledFrame.data(), w, h);
                src = scaledFrame.data();
            }
            const int cols = (w + TS - 1) / TS, rows = (h + TS - 1) / TS;
            const size_t total = size_t(cols) * rows;
            const bool restart = key || w != exW || h != exH || tiles.size() != total;
            exPic = src;
            exW = w; exH = h;
            freshHash.resize(total);
            WorkPool::instance().run(std::min(maxEncodeThreads, rows), [&](int part) {
                for (int ty = part; ty < rows; ty += std::min(maxEncodeThreads, rows))
                    for (int tx = 0; tx < cols; ++tx)
                        freshHash[size_t(ty) * cols + tx] = hashTile(src + (size_t(ty) * TS * w + size_t(tx) * TS) * 4, w * 4,
                                                                     std::min(TS, w - tx * TS), std::min(TS, h - ty * TS));
            });
            if (!syncVideo()) return false;
            const uint64_t now = net::nowUs();
            if (restart) {
                tiles.assign(total, TileState{});
                sentPic.resize(size_t(w) * h * 4);
            }
            changed.clear();
            for (size_t i = 0; i < total; ++i) {
                if (!restart && tiles[i].hash == freshHash[i]) continue;
                tiles[i].hash = freshHash[i];
                tiles[i].changedUs = now;
                tiles[i].exact = false;
                changed.push_back(int(i));
            }
            inexact = size_t(std::count_if(tiles.begin(), tiles.end(), [](const TileState& t) { return !t.exact; }));
            if (!restart && changed.empty()) return settle(tgt);

            // Small change: lossless right away. After giving up on a large one, wait before compressing for nothing again.
            if (gaveUpFrames > 0) --gaveUpFrames;
            if (!restart && changed.size() <= total * 2 / 5 && (gaveUpFrames == 0 || changed.size() < gaveUpAt / 2)) {
                encodeBatch(changed, cols);
                size_t bytes = 16;
                for (const EncodedTile& t : exactTiles) bytes += 14 + t.data.size();
                bool sent = false;
                if (bytes <= kMaxExactBytes && !sendExact(changed, changed.size(), tgt, sent)) return false;
                if (sent) return settle(tgt);
                gaveUpAt = changed.size();
                gaveUpFrames = 5;
            }
            if (!settle(tgt)) return false; // before the video: tiles it sends must be in the bitmap
            const std::vector<uint8_t>* keep = nullptr;
            if (!restart && inexact < total) {
                keepMask.assign((total + 7) / 8, 0);
                for (size_t i = 0; i < total; ++i) if (tiles[i].exact) keepMask[i / 8] |= uint8_t(1u << (i % 8));
                keep = &keepMask;
            }
            for (TileState& t : tiles) if (!t.exact) t.known = false; // the video paints over these
            return sendH264(src, w, h, tgt, restart, keep);
        };

        // True while the network has not drained the frames already sent: skip capturing instead of queueing.
        auto videoCongested = [&](uint64_t now) -> bool {
            std::lock_guard<std::mutex> lk(ackMx_);
            if (unacked_.empty()) return false;
            uint64_t age = now - unacked_.front().sentUs;
            if (age > 5000000) { unacked_.clear(); exactWindow_.forget(); return false; } // never stall forever
            uint64_t base = baseDelayUs == UINT64_MAX ? 100000 : baseDelayUs;
            uint64_t limit = std::max<uint64_t>(100000, base * 2 + 60000);
            return unacked_.size() >= size_t(std::max(2, fps_.load() / 3)) || age > limit;
        };

        // Every 500 ms: lower the bitrate when queueing delay grows, raise it slowly when the link has room.
        auto adjustBitrate = [&](uint64_t now) {
            uint64_t sumUs = 0, oldestAge = 0;
            uint32_t cnt = 0;
            {
                std::lock_guard<std::mutex> lk(ackMx_);
                sumUs = ackDelaySumUs_; cnt = ackCount_;
                ackDelaySumUs_ = 0; ackCount_ = 0;
                if (!unacked_.empty()) oldestAge = now - unacked_.front().sentUs;
            }
            double secs = double(now - ctlWindowStartUs) / 1e6;
            double sentKbps = secs > 0 ? double(ctlBytes) * 8.0 / 1000.0 / secs : 0.0;
            uint64_t avg = cnt ? sumUs / cnt : oldestAge;
            if (cnt) {
                if (now - baseResetUs > 10000000) { basePrevUs = baseNowUs; baseNowUs = avg; baseResetUs = now; } // follow route changes
                baseNowUs = std::min(baseNowUs, avg);
                baseDelayUs = std::min(baseNowUs, basePrevUs);
            }
            uint64_t base = baseDelayUs == UINT64_MAX ? avg : baseDelayUs;
            uint64_t queueUs = avg > base ? avg - base : 0;
            slowWindows = queueUs > 60000 ? slowWindows + 1 : 0;
            int next = bitrateKbps;
            if (queueUs > 150000 || oldestAge > 400000 || avg > 300000) {
                next = int(bitrateKbps * 0.7);
                lastDecreaseUs = now;
            } else if (slowWindows >= 2) {
                // A moderate queue that stays is lag the user feels on every click. Wi-Fi jitter alone must not ruin the picture.
                next = std::max(int(bitrateKbps * 0.85), std::min(bitrateKbps, maxKbps / 8));
                lastDecreaseUs = now;
            } else if (queueUs < 30000 && oldestAge < 200000 && sentKbps > bitrateKbps * 0.5 && now - lastDecreaseUs > 2000000) {
                next = int(bitrateKbps * 1.25) + 100; // ramp up fast when the link drains everything (video, scrolling)
            }
            next = std::clamp(next, minKbps, maxKbps);
            if (next != bitrateKbps) {
                bitrateKbps = next;
                enc.setBitrate(bitrateKbps);
            }
            if (profile) {
                wchar_t buf[200];
                swprintf(buf, 200, L"[rede] bitrate %d kbps | enviado %.0f kbps | atraso %.0f ms (base %.0f) | fila %.0f ms",
                         bitrateKbps, sentKbps, double(avg) / 1000.0, double(base) / 1000.0, double(queueUs) / 1000.0);
                appendLogFile(buf);
            }
            ctlBytes = 0;
            ctlWindowStartUs = now;
        };

        while (alive_) {
            uint64_t nowMsVal = net::nowMs();
            uint64_t nowUs = net::nowUs();
            if (nowMsVal - lastDesktopCheck >= 30) {
                lastDesktopCheck = nowMsVal;
                if (desktop::sync()) { // login screen or UAC prompt came up or went away: capture belongs to one desktop
                    appliedTarget = -2;
                    haveCursor_ = false;
                }
            }
            if (nowMsVal - lastMonitorCheck >= 1000) {
                lastMonitorCheck = nowMsVal;
                checkMonitors();
            }
            if ((clientCaps_ & proto::CAP_CURSOR) && nowMsVal - lastCursorCheck >= 15) {
                lastCursorCheck = nowMsVal;
                sendCursorIfChanged();
            }
            int target = 0;
            uint32_t gen = 0;
            CaptureTarget tgt;
            {
                std::lock_guard<std::mutex> lk(targetsMx_);
                target = targetIndex_.load();
                if (target < 0 || target >= int(targets_.size())) target = 0;
                tgt = targets_[size_t(target)];
                gen = targetsGen_;
            }
            bool switchTarget = (target != appliedTarget || gen != appliedGen);
            if (seenGpu != server_->gpuEncode_.load() || seenNative != server_->nativeRes_.load() || seenSharp != server_->sharp_.load()) {
                seenSharp = server_->sharp_.load();
                seenGpu = server_->gpuEncode_.load();
                seenNative = server_->nativeRes_.load();
                forceFull_ = true; // apply now, even on a static screen
            }
            if (const bool on = server_->hevc_.load(); on != seenHevc) {
                seenHevc = on;
                hevcFailed = false; // turning it on again tries again
                forceFull_ = true;
                sendSessionInfo();
            }
            if (const int f = fps_; f != seenFps) {
                seenFps = f;
                frameIntervalUs = 1000000ull / uint64_t(f);
                nextFrameUs = nowUs;
                forceFull_ = true; // the encoder is created again for the new rate
            }
            bool wantNow = switchTarget || forceFull_.load() || nowUs >= nextFrameUs;
            bool gated = false;
            if (h264Active && wantNow && !switchTarget && !forceFull_.load() && videoCongested(nowUs)) {
                wantNow = false;
                gated = true;
            }
            if (h264Active && nowUs - ctlWindowStartUs >= 500000) {
                encLane.wait(); // twice a second
                if (enc.ready()) adjustBitrate(nowUs);
            }

            if (switchTarget) {
                std::wstring err;
                if (!cap.init(tgt.rect, err)) {
                    if (capFailCount++ < 3) log(3, L"Falha ao capturar tela: " + err);
                    Sleep(300);
                    nextFrameUs = net::nowUs();
                    continue;
                }
                int w = cap.width(), h = cap.height();
                tileCols = (w + TS - 1) / TS;
                tileRows = (h + TS - 1) / TS;
                prevHash.assign(size_t(tileCols) * tileRows, 0);
                appliedTarget = target;
                appliedGen = gen;
                forceFull_ = true;
                haveEncoded = false;
                exPic = nullptr;
                h264Active = clientH264 && !h264Failed;
                if (h264Active) setupEncoder(w, h);
                if (cap.backendInfo() != lastBackend) {
                    lastBackend = cap.backendInfo();
                    log(0, L"Captura de tela (" + tgt.label + L"): " + lastBackend);
                }
            }

            if (wantNow && appliedTarget >= 0) {
                uint64_t pG0 = profile ? net::nowUs() : 0;
                ScreenCapturer::GrabResult gr = cap.grab();
                if (profile) profGrab += net::nowUs() - pG0;
                if (cap.backendInfo() != lastBackend) {
                    lastBackend = cap.backendInfo();
                    log(0, L"Captura de tela alterada: " + lastBackend);
                }
                if (gr == ScreenCapturer::GrabResult::Unchanged) {
                    // DXGI reported no new desktop image (static screen or cursor-only update).
                    if (h264Active && haveEncoded) {
                        // Keyframe requests and quality refinement still need the last image.
                        bool key = forceFull_.exchange(false);
                        if (clientExact && seenSharp) {
                            if (key ? !sendSharp(cap.data(), cap.width(), cap.height(), target, true) : !settle(target)) break;
                        } else if (key || (refinesLeft > 0 && net::nowUs() - lastEncodeUs >= 120000)) {
                            if (!sendH264(cap.data(), cap.width(), cap.height(), target, key)) break;
                            if (!key) --refinesLeft;
                        }
                    }
                    uint64_t doneUs = net::nowUs();
                    nextFrameUs += frameIntervalUs;
                    if (nextFrameUs <= doneUs + 1) nextFrameUs = doneUs + 1;
                    if (switchTarget) nextFrameUs = doneUs + 2000;
                } else if (gr == ScreenCapturer::GrabResult::Failed) {
                    if (capFailCount++ < 3) log(2, L"Falha temporária ao ler a tela (desktop bloqueado ou em transição?).");
                    nextFrameUs = net::nowUs() + 250000;
                } else if (h264Active) {
                    capFailCount = 0;
                    int w = cap.width(), h = cap.height();
                    const uint8_t* cur = cap.data();
                    bool key = forceFull_.exchange(false) || switchTarget;
                    uint64_t pH0 = profile ? net::nowUs() : 0;
                    // Exact mode compares tile by tile anyway; hash the whole image only to avoid scaling a still one.
                    int streamW = 0, streamH = 0;
                    streamSize(w, h, streamW, streamH);
                    const bool byTile = clientExact && seenSharp && streamW == w && streamH == h;
                    uint64_t hsh = byTile ? 0 : hashTile(cur, w * 4, w, h);
                    uint64_t pS0 = profile ? net::nowUs() : 0;
                    if (profile) profHash += pS0 - pH0;
                    if (clientExact && seenSharp) {
                        if (byTile || key || !haveEncoded || hsh != lastFrameHash) {
                            if (!sendSharp(cur, w, h, target, key || !haveEncoded)) break;
                            lastFrameHash = hsh;
                            haveEncoded = true;
                        } else {
                            // The capture buffer may have moved, but it holds the same image as last time.
                            if (exPic && exW == w && exH == h) exPic = cur;
                            if (!settle(target)) break;
                        }
                    } else if (key || !haveEncoded || hsh != lastFrameHash) {
                        if (!sendH264(cur, w, h, target, key)) break;
                        lastFrameHash = hsh;
                        haveEncoded = true;
                        refinesLeft = 4; // a few extra frames once motion stops sharpen the static image
                    } else if (refinesLeft > 0 && net::nowUs() - lastEncodeUs >= 120000) {
                        if (!sendH264(cur, w, h, target, false)) break;
                        --refinesLeft;
                    }
                    if (profile) {
                        profSend += net::nowUs() - pS0;
                        ++profFrames;
                        uint64_t nowU = net::nowUs();
                        if (nowU - profStart >= 2000000) {
                            double secs = double(nowU - profStart) / 1e6;
                            wchar_t buf[320];
                            swprintf(buf, 320, L"[perfil] H.264 %.1f fps | captura %.1f ms | hash %.1f ms | codificar+enviar %.1f ms (H.264 %.1f, rede %.1f) | quadros enviados %.0f | %.2f MB/s | %d kbps",
                                     double(profFrames) / secs, double(profGrab) / double(profFrames) / 1000.0,
                                     double(profHash) / double(profFrames) / 1000.0, double(profSend) / double(profFrames) / 1000.0,
                                     double(profEnc.load()) / double(profFrames) / 1000.0, double(profNet.load()) / double(profFrames) / 1000.0,
                                     double(profTiles.load()), double(profBytes.load()) / secs / 1e6, bitrateKbps);
                            appendLogFile(buf);
                            profStart = nowU; profGrab = profHash = profSend = profTiles = profBytes = profFrames = profEnc = profNet = 0;
                        }
                    }
                    uint64_t doneUs = net::nowUs();
                    nextFrameUs += frameIntervalUs;
                    if (nextFrameUs <= doneUs + 1) nextFrameUs = doneUs + 1;
                } else {
                    capFailCount = 0;
                    int w = cap.width(), h = cap.height();
                    int stride = w * 4;
                    bool full = forceFull_.exchange(false) || switchTarget;
                    const uint8_t* cur = cap.data();
                    curH = h;
                    dirty.clear();
                    uint64_t pH0 = profile ? net::nowUs() : 0;
                    for (int ty = 0; ty < tileRows; ++ty) {
                        for (int tx = 0; tx < tileCols; ++tx) {
                            int px = tx * TS, py = ty * TS;
                            int tw = std::min(TS, w - px), th = std::min(TS, h - py);
                            size_t idx = size_t(ty) * tileCols + tx;
                            uint64_t hsh = hashTile(cur + (size_t(py) * w + px) * 4, stride, tw, th);
                            if (full || hsh != prevHash[idx]) {
                                dirty.push_back(int(idx));
                                prevHash[idx] = hsh;
                            }
                        }
                    }
                    uint64_t pS0 = profile ? net::nowUs() : 0;
                    if (profile) profHash += pS0 - pH0;
                    if (!dirty.empty()) {
                        bool parallel = false;
                        if (dirty.size() >= 24 && maxEncodeThreads > 1) {
                            // Parallel LZ4 across tile ranges (full-screen pan/zoom).
                            parallel = true;
                            encoded.resize(dirty.size());
                            const int T = std::min<int>(maxEncodeThreads, int(dirty.size() / 6));
                            const int chunk = int((dirty.size() + size_t(T) - 1) / size_t(T));
                            auto worker = [&](int t) {
                                int a = t * chunk, b = std::min<int>(int(dirty.size()), (t + 1) * chunk);
                                std::vector<uint8_t> raw, comp(lz4MaxCompressedSize(TS * TS * 4) + 64);
                                for (int i = a; i < b; ++i) encodeTile(dirty[size_t(i)], cur, w, raw, comp, encoded[size_t(i)]);
                            };
                            WorkPool::instance().run(T, worker);
                        }

                        net::ByteWriter fw;
                        size_t reserveBytes = std::min<size_t>(dirty.size() * 512 + 64, 2u * 1024 * 1024);
                        fw.reserve(reserveBytes);
                        fw.u32(frameId++);
                        fw.u32(uint32_t(w));
                        fw.u32(uint32_t(h));
                        fw.u16(uint16_t(target));
                        fw.u16(0); // tileCount patched below
                        fw.u8(full ? proto::FF_FULL : 0);
                        fw.u8(0);
                        fw.u16(0);
                        uint16_t tilesWritten = 0;
                        bool overflow = false;
                        for (size_t di = 0; di < dirty.size(); ++di) {
                            EncodedTile* et = nullptr;
                            if (parallel) {
                                et = &encoded[di];
                            } else {
                                seqTile.data.clear();
                                encodeTile(dirty[di], cur, w, tileRaw, tileComp, seqTile);
                                et = &seqTile;
                            }
                            if (fw.size() + 14 + et->data.size() > proto::kMaxRecord - 16) {
                                overflow = true;
                                // Tiles not sent must be detected again on the next frame.
                                for (size_t k = di; k < dirty.size(); ++k) prevHash[size_t(dirty[k])] = 0;
                                break;
                            }
                            fw.u16(et->x); fw.u16(et->y); fw.u16(et->w); fw.u16(et->h);
                            fw.u8(et->codec); fw.u8(0); fw.u32(uint32_t(et->data.size()));
                            fw.bytes(et->data.data(), et->data.size());
                            ++tilesWritten;
                        }
                        if (tilesWritten > 0) {
                            fw.vec()[14] = uint8_t(tilesWritten);
                            fw.vec()[15] = uint8_t(tilesWritten >> 8);
                            if (!channel_.sendMsg(proto::MSG_VIDEO_FRAME, fw.vec())) {
                                log(3, L"Falha ao enviar quadro de vídeo ao cliente; encerrando sessão.");
                                alive_ = false;
                                ::shutdown(sock_, SD_BOTH);
                                break;
                            } else if (profile) {
                                profBytes += fw.size();
                            }
                            if (profile) profTiles += tilesWritten;
                        }
                        if (overflow) {
                            forceFull_ = false;
                            if (capFailCount++ < 3) log(2, L"Quadro grande demais para envio em uma única mensagem; parte das regiões será enviada nos próximos quadros.");
                        }
                    }
                    if (profile) {
                        profSend += net::nowUs() - pS0;
                        ++profFrames;
                        uint64_t nowU = net::nowUs();
                        if (nowU - profStart >= 2000000) {
                            double secs = double(nowU - profStart) / 1e6;
                            double ms = 1000.0;
                            wchar_t buf[320];
                            swprintf(buf, 320, L"[perfil] %.1f fps | captura %.1f ms | diff %.1f ms | codificar+enviar %.1f ms | regioes/quadro %.0f | %.2f MB/s",
                                     double(profFrames) / secs, double(profGrab) / double(profFrames) / ms,
                                     double(profHash) / double(profFrames) / ms, double(profSend) / double(profFrames) / ms,
                                     double(profTiles.load()) / double(profFrames), double(profBytes.load()) / secs / 1e6);
                            appendLogFile(buf);
                            profStart = nowU; profGrab = profHash = profSend = profTiles = profBytes = profFrames = 0;
                        }
                    }
                    // Fixed-rate pacing in microseconds (avoids 60 Hz drift caused by integer millisecond intervals).
                    uint64_t doneUs = net::nowUs();
                    nextFrameUs += frameIntervalUs;
                    if (nextFrameUs <= doneUs + 1) nextFrameUs = doneUs + 1;
                }
            }

            if (nowMsVal - lastPing >= 2000) {
                lastPing = nowMsVal;
                net::ByteWriter pw; pw.u64(nowMsVal);
                if (!channel_.sendMsg(proto::MSG_PING, pw.vec())) {
                    alive_ = false;
                    ::shutdown(sock_, SD_BOTH);
                    break;
                }
            }

            if (gated) {
                Sleep(2);
            } else {
                int64_t waitUs = int64_t(nextFrameUs) - int64_t(net::nowUs());
                if (waitUs > 1500) {
                    int64_t ms = (waitUs - 500) / 1000;
                    if (ms < 1) ms = 1;
                    if (ms > 40) ms = 40;
                    Sleep(DWORD(ms));
                } else if (waitUs > 120) {
                    Sleep(0); // yield the rest of the time slice, then poll the deadline (sub-millisecond accuracy)
                }
            }
        }
    }

    void log(int level, const std::wstring& text) {
        appendLogFile(text);
        ServerEvent ev;
        ev.type = ServerEventType::Log;
        ev.level = level;
        ev.text = text;
        server_->postEvent(std::move(ev));
    }

    Server* server_;
    SOCKET sock_;
    std::string clientIp_;
    std::string clientName_;
    net::EncryptedChannel channel_;
    mutable std::mutex targetsMx_;
    std::vector<CaptureTarget> targets_;
    uint32_t targetsGen_ = 0; // bumped when targets_ is replaced
    HCURSOR lastCursor_ = nullptr; // capture thread only
    bool haveCursor_ = false;
    std::atomic<int> fps_; // the client may change it during the session
    std::atomic<bool> alive_{true};
    std::atomic<int> targetIndex_;
    std::atomic<bool> forceFull_{true};
    std::atomic<bool> clientRefusedHevc_{false};
    std::atomic<int> rttMs_{-1};
    uint32_t clientCaps_ = 0;
    uint64_t startMs_;

    // H.264 congestion control: frames sent and not yet acknowledged by the client.
    struct SentFrame { uint32_t id; uint64_t sentUs; bool exact = false; };
    std::mutex ackMx_;
    std::deque<SentFrame> unacked_;
    uint64_t ackDelaySumUs_ = 0;
    uint32_t ackCount_ = 0;
    std::thread captureThread_;
    std::thread fileThread_;
    WifiStreaming wifi_;
    FileLane fileLane_;
    FileWindow window_;
    FileWindow exactWindow_; // lossless tiles in flight
    std::condition_variable outCv_;
    mutable std::mutex reasonMx_;
    std::wstring stopReason_;

    // Input tracking (rx thread only).
    uint32_t pressedButtons_ = 0;
    uint16_t lastNx_ = 0, lastNy_ = 0;
    bool haveLastPos_ = false;
    std::unordered_map<uint16_t, PressedKey> pressedKeys_;

    // Transfers.
    std::atomic<uint32_t> nextFileId_{1};
    std::unordered_map<uint32_t, IncomingFileState> incoming_;
    mutable std::mutex outMx_;
    std::deque<std::shared_ptr<OutJob>> outQueue_;
    std::vector<uint8_t> chunkBuf_;
};

// ------------------------------- Server -------------------------------

Server::Server() = default;
Server::~Server() { stop(); }

void Server::postEvent(ServerEvent&& ev) {
    HWND h = nullptr;
    { std::lock_guard<std::mutex> lk(notifyMx_); h = notify_; }
    if (h) {
        auto* p = new ServerEvent(std::move(ev));
        if (!PostMessageW(h, kMsgServerEvent, 0, reinterpret_cast<LPARAM>(p))) delete p;
    }
}

void Server::log(int level, const std::wstring& text) {
    appendLogFile(text);
    ServerEvent ev;
    ev.type = ServerEventType::Log;
    ev.level = level;
    ev.text = text;
    postEvent(std::move(ev));
}

void Server::releaseSlot() { slotBusy_ = false; }

void Server::setPassword(const std::string& password) {
    std::lock_guard<std::mutex> lk(passwordMx_);
    password_ = password;
}

void Server::setKeepAwake(bool v) {
    opt_.keepAwake = v;
    if (running_.load()) SetThreadExecutionState(v ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED : ES_CONTINUOUS);
}

bool Server::refreshTargets(std::vector<CaptureTarget>& out, int& initialTarget) {
    int cfg = opt_.monitorConfig;
    auto fresh = buildCaptureTargets(enumerateMonitors(), cfg);
    std::lock_guard<std::mutex> lk(targetsMx_);
    const bool changed = !sameTargets(fresh, targets_);
    if (changed) {
        targets_ = std::move(fresh);
        initialTarget_ = targetIndexForMonitorConfig(targets_, opt_.monitorConfig);
    }
    out = targets_;
    initialTarget = initialTarget_;
    return changed;
}

bool Server::start(const ServerOptions& opt, HWND notify, std::wstring& err) {
    if (running_.load()) { err = L"O servidor já está ativo."; return false; }
    opt_ = opt;
    opt_.fps = std::clamp(opt_.fps, 5, 60);
    requireApproval_ = opt_.requireApproval;
    clipboard_ = opt_.clipboard;
    gpuEncode_ = opt_.gpuEncode;
    nativeRes_ = opt_.nativeResolution;
    sharp_ = opt_.sharp;
    hevc_ = opt_.hevc;
    { std::lock_guard<std::mutex> lk(passwordMx_); password_ = opt_.password; }
    {
        std::lock_guard<std::mutex> lk(targetsMx_);
        auto monitors = enumerateMonitors();
        int cfg = opt.monitorConfig;
        targets_ = buildCaptureTargets(monitors, cfg);
        initialTarget_ = targetIndexForMonitorConfig(targets_, opt.monitorConfig);
    }
    SOCKET s = net::tcpListen(opt_.port, err);
    if (s == INVALID_SOCKET) {
        log(3, L"Não foi possível iniciar o servidor: " + err);
        return false;
    }
    { std::lock_guard<std::mutex> lk(notifyMx_); notify_ = notify; }
    listen_ = s;
    slotBusy_ = false;
    {
        std::lock_guard<std::mutex> lk(activeMx_);
        active_.reset();
    }
    running_ = true;
    setKeepAwake(opt_.keepAwake);
    timeBeginPeriod(1); // 1 ms timer resolution for accurate frame pacing in the capture loop
    acceptThread_ = std::thread([this] { acceptLoop(); });
    log(1, L"Servidor ativo na porta " + std::to_wstring(opt_.port) + L".");
    return true;
}

void Server::stop() {
    if (!running_.load() && !acceptThread_.joinable()) {
        { std::lock_guard<std::mutex> lk(notifyMx_); notify_ = nullptr; }
        return;
    }
    running_ = false;
    if (acceptThread_.joinable()) acceptThread_.join();
    if (listen_ != INVALID_SOCKET) {
        closesocket(listen_);
        listen_ = INVALID_SOCKET;
    }
    std::shared_ptr<Session> s;
    { std::lock_guard<std::mutex> lk(activeMx_); s = active_; }
    {
        std::lock_guard<std::mutex> lk(activeMx_);
        for (SOCKET ps : pendingSockets_) ::shutdown(ps, SD_BOTH);
    }
    if (s) s->requestStop(L"Servidor encerrado.");
    {
        std::unique_lock<std::mutex> lk(activeMx_);
        activeCv_.wait_for(lk, std::chrono::seconds(8), [this] { return !active_ && pending_ == 0; });
    }
    SetThreadExecutionState(ES_CONTINUOUS);
    timeEndPeriod(1);
    log(0, L"Servidor parado.");
    { std::lock_guard<std::mutex> lk(notifyMx_); notify_ = nullptr; }
}

void Server::acceptLoop() {
    while (running_.load()) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(listen_, &rf);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        int sel = select(0, &rf, nullptr, nullptr, &tv);
        if (!running_.load()) break;
        if (sel <= 0) continue;
        if (!FD_ISSET(listen_, &rf)) continue;
        sockaddr_in addr{};
        int alen = sizeof(addr);
        SOCKET c = accept(listen_, reinterpret_cast<sockaddr*>(&addr), &alen);
        if (c == INVALID_SOCKET) continue;
        net::setNoDelay(c, true);
        {
            std::lock_guard<std::mutex> lk(activeMx_);
            int& mine = preAuth_[net::sockaddrIp(addr)];
            if (mine >= kMaxPreAuthPerIp || preAuthTotal_ >= kMaxPreAuthTotal) {
                closesocket(c);
                continue;
            }
            ++mine;
            ++preAuthTotal_;
            pendingSockets_.push_back(c);
            ++pending_;
        }
        std::thread([this, c, addr] { handleConnection(c, addr); }).detach();
    }
}

namespace {
struct ApprovalDialog {
    const std::atomic<bool>* running;
    DWORD shown = 0;
};

HRESULT CALLBACK approvalCallback(HWND h, UINT msg, WPARAM wParam, LPARAM, LONG_PTR ref) {
    auto* d = reinterpret_cast<ApprovalDialog*>(ref);
    if (msg == TDN_CREATED) {
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(h);
    } else if (msg == TDN_TIMER) {
        const DWORD secs = DWORD(wParam) / 1000;
        if (!d->running->load() || secs >= DWORD(kApprovalSeconds)) {
            SendMessageW(h, TDM_CLICK_BUTTON, IDNO, 0);
        } else if (secs != d->shown) {
            d->shown = secs;
            std::wstring t = L"Recusa automática em " + std::to_wstring(kApprovalSeconds - int(secs)) + L" s.";
            SendMessageW(h, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, reinterpret_cast<LPARAM>(t.c_str()));
        }
    }
    return S_OK;
}
} // namespace

// Refusing is the default (Enter, Esc, closing the window or no answer).
bool Server::askApproval(const std::wstring& clientName, const std::wstring& ip) {
    const std::wstring text = L"O computador \"" + clientName + L"\" (" + ip + L") quer ver e controlar este computador.";
    typedef HRESULT (WINAPI *TaskDialogFn)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);
    HMODULE cc = LoadLibraryW(L"comctl32.dll");
    auto fn = cc ? reinterpret_cast<TaskDialogFn>(reinterpret_cast<void*>(GetProcAddress(cc, "TaskDialogIndirect"))) : nullptr;
    int pressed = IDNO;
    bool shown = false;
    if (fn) {
        ApprovalDialog d{ &running_ };
        const TASKDIALOG_BUTTON buttons[] = { { IDYES, L"Permitir" }, { IDNO, L"Recusar" } };
        const std::wstring footer = L"Recusa automática em " + std::to_wstring(kApprovalSeconds) + L" s.";
        TASKDIALOGCONFIG c{};
        c.cbSize = sizeof(c);
        c.dwFlags = TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION;
        c.pszWindowTitle = L"LinceDesk — autorizar conexão";
        c.pszMainIcon = TD_WARNING_ICON;
        c.pszMainInstruction = L"Permitir o acesso remoto?";
        c.pszContent = text.c_str();
        c.pszFooter = footer.c_str();
        c.cButtons = 2;
        c.pButtons = buttons;
        c.nDefaultButton = IDNO;
        c.pfCallback = approvalCallback;
        c.lpCallbackData = reinterpret_cast<LONG_PTR>(&d);
        shown = SUCCEEDED(fn(&c, &pressed, nullptr, nullptr));
    }
    if (!shown) {
        pressed = MessageBoxW(nullptr, (text + L"\n\nPermitir a conexão?").c_str(), L"LinceDesk — autorizar conexão",
                              MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
    }
    if (cc) FreeLibrary(cc);
    return pressed == IDYES;
}

void Server::handleConnection(SOCKET sock, sockaddr_in addr) {
    const std::string ip = net::sockaddrIp(addr);
    const uint64_t deadline = net::nowMs() + kHandshakeTimeoutMs;
    struct PreAuthGuard {
        Server* srv;
        const std::string& ip;
        bool held = true;
        void release() {
            if (!held) return;
            held = false;
            std::lock_guard<std::mutex> lk(srv->activeMx_);
            auto it = srv->preAuth_.find(ip);
            if (it != srv->preAuth_.end() && --it->second <= 0) srv->preAuth_.erase(it);
            --srv->preAuthTotal_;
        }
        ~PreAuthGuard() { release(); }
    } preAuth{ this, ip };
    struct PendingGuard {
        Server* srv;
        SOCKET sock;
        ~PendingGuard() {
            std::lock_guard<std::mutex> lk(srv->activeMx_);
            auto& v = srv->pendingSockets_;
            v.erase(std::remove(v.begin(), v.end(), sock), v.end());
            if (srv->pending_ > 0) --srv->pending_;
            srv->activeCv_.notify_all();
        }
    } pendingGuard{ this, sock };

    struct SlotGuard {
        Server* srv;
        bool held = false;
        ~SlotGuard() { if (held) srv->releaseSlot(); }
    } slotGuard{ this, false };

    auto closeNow = [&]() {
        ::shutdown(sock, SD_BOTH);
        closesocket(sock);
    };
    auto writeU16 = [](uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); };
    auto writeU32 = [](uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8)); };

    net::setTimeouts(sock, kHandshakeTimeoutMs, kHandshakeTimeoutMs);
    net::enableKeepAlive(sock, 10000, 2000);

    uint8_t chello[proto::kCHelloSize];
    if (!net::recvAllUntil(sock, chello, sizeof(chello), deadline)) { closeNow(); return; }
    uint32_t magic = uint32_t(chello[0]) | (uint32_t(chello[1]) << 8) | (uint32_t(chello[2]) << 16) | (uint32_t(chello[3]) << 24);
    uint16_t version = uint16_t(chello[4]) | (uint16_t(chello[5]) << 8);
    auto sendSHeader = [&](uint16_t status, const uint8_t nonce[32]) {
        uint8_t buf[proto::kSHeaderSize] = {};
        writeU32(buf, proto::kMagic);
        writeU16(buf + 4, proto::kVersion);
        writeU16(buf + 6, status);
        if (nonce) memcpy(buf + 8, nonce, 32);
        net::sendAll(sock, buf, sizeof(buf));
    };
    if (magic != proto::kMagic || version != proto::kVersion) {
        sendSHeader(proto::HS_BAD_VERSION, nullptr);
        closeNow();
        return;
    }
    if (!running_.load()) { closeNow(); return; }
    // Only authenticated clients ever own the slot; it is taken after the password check below.
    // Who is connected is only told to those who know the password, so newer clients go through the check first.
    const bool tellsWho = ((uint16_t(chello[6]) | (uint16_t(chello[7]) << 8)) & proto::CH_BUSY_NAME) != 0;
    if (slotBusy_.load() && !tellsWho) {
        sendSHeader(proto::HS_BUSY, nullptr);
        closeNow();
        return;
    }

    uint64_t waitMs = 0;
    if (isLocked(ip, waitMs)) {
        sendSHeader(proto::HS_LOCKED, nullptr);
        log(2, L"Conexão de " + wide(ip) + L" bloqueada temporariamente (muitas tentativas de senha).");
        closeNow();
        return;
    }

    uint8_t snonce[32];
    crypto::randomBytes(snonce, sizeof(snonce));
    sendSHeader(proto::HS_OK, snonce);

    uint8_t cproof[proto::kProofSize]; // read before the (slow) key derivation: silent connections cost no CPU
    if (!net::recvAllUntil(sock, cproof, sizeof(cproof), deadline)) { closeNow(); return; }
    net::HandshakeKeys hk;
    const uint8_t* cnonce = chello + 8;
    std::string currentPassword;
    { std::lock_guard<std::mutex> lk(passwordMx_); currentPassword = password_; }
    net::deriveHandshakeKeys(currentPassword, cnonce, snonce, hk);

    uint8_t reply[proto::kAuthReplySize] = {};
    if (!crypto::constantTimeEqual(cproof, hk.clientProof, 32)) {
        reply[0] = 0;
        net::sendAll(sock, reply, sizeof(reply));
        int attempt = 0;
        {
            std::lock_guard<std::mutex> lk(lockMx_);
            auto& f = failures_[ip];
            uint64_t now = net::nowMs();
            if (now >= f.until) { if (f.until != 0) f.fails = 0; }
            ++f.fails;
            attempt = f.fails;
            if (f.fails >= 5) { f.until = now + 30000; f.fails = 0; attempt = 5; }
        }
        if (attempt >= 5) log(2, L"Senha incorreta de " + wide(ip) + L". IP bloqueado por 30 segundos.");
        else log(2, L"Senha incorreta de " + wide(ip) + L" (tentativa " + std::to_wstring(attempt) + L" de 5).");
        Sleep(200);
        closeNow();
        return;
    }
    clearFailures(ip);
    preAuth.release();
    reply[0] = 1;
    memcpy(reply + 1, hk.serverProof, 32);
    if (!net::sendAll(sock, reply, sizeof(reply))) { closeNow(); return; }

    net::EncryptedChannel ch;
    ch.attach(sock);
    if (!ch.setKeys(hk.encS2C, hk.nonceS2C, hk.encC2S, hk.nonceC2S)) { closeNow(); return; }
    net::setTimeouts(sock, kHandshakeTimeoutMs, kHandshakeTimeoutMs);

    uint16_t msgType = 0;
    std::vector<uint8_t> payload;
    if (!ch.recvMsg(msgType, payload) || msgType != proto::MSG_CLIENT_HELLO) { closeNow(); return; }
    std::string nameUtf8;
    uint32_t clientCaps = 0;
    {
        net::ByteReader r(payload);
        uint32_t ver = 0;
        if (!r.str(nameUtf8, 128) || !r.u32(ver)) nameUtf8 = "Cliente";
        else if (!r.u32(clientCaps)) clientCaps = 0; // clients before 1.0.0-beta4 send no capabilities
    }
    std::string clientName = nameUtf8.empty() ? "Cliente" : nameUtf8;

    if (slotBusy_.exchange(true)) {
        if (tellsWho) {
            net::ByteWriter w;
            w.str(utf8(this->clientName())); // empty while the other connection still waits for approval
            ch.sendMsg(proto::MSG_BUSY, w.vec());
            log(2, L"\"" + wide(clientName) + L"\" (" + wide(ip) + L") tentou conectar com uma sessão em andamento.");
            closeNow();
            return;
        }
        std::string busy = "O computador remoto já está em uma sessão ativa.";
        ch.sendMsg(proto::MSG_DISCONNECT, reinterpret_cast<const uint8_t*>(busy.data()), uint32_t(busy.size()));
        closeNow();
        return;
    }
    slotGuard.held = true;

    if (requireApproval_.load()) {
        bool allowed = false;
        if (desktop::following()) {
            // Windows and desktop switching do not mix on one thread, and this one goes on to inject input.
            std::thread([&] {
                desktop::sync();
                allowed = askApproval(wide(clientName), wide(ip));
            }).join();
        } else {
            allowed = askApproval(wide(clientName), wide(ip));
        }
        if (!allowed) {
            std::string refusal = "Conexão recusada pelo computador remoto.";
            ch.sendMsg(proto::MSG_DISCONNECT, reinterpret_cast<const uint8_t*>(refusal.data()), uint32_t(refusal.size()));
            log(2, L"Conexão de \"" + wide(clientName) + L"\" (" + wide(ip) + L") recusada pelo usuário.");
            closeNow();
            return;
        }
    }
    if (!running_.load()) { closeNow(); return; }

    std::vector<CaptureTarget> targets;
    int initialTarget = 0;
    refreshTargets(targets, initialTarget);
    auto session = std::make_shared<Session>(this, sock, ip, clientName, hk, targets, initialTarget, opt_.fps, clientCaps);
    {
        std::lock_guard<std::mutex> lk(activeMx_);
        active_ = session;
    }
    slotGuard.held = false; // slot is owned by the session now and released in onSessionEnded()

    bool started = session->begin();
    if (started) {
        ServerEvent ev;
        ev.type = ServerEventType::SessionStarted;
        ev.text = wide(clientName) + L" (" + wide(ip) + L")";
        ev.detail = wide(ip);
        postEvent(std::move(ev));
        log(1, L"Cliente conectado: " + wide(clientName) + L" (" + wide(ip) + L").");
    }
    // The state belongs to this thread; the PC and display stay on for the whole session.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    session->run();
    SetThreadExecutionState(ES_CONTINUOUS);
    // ~session closes the socket (destructor of the local shared_ptr is last), then ~PendingGuard removes it from pendingSockets_.
}

void Server::onSessionEnded(Session* s) {
    std::wstring label = s->clientName() + L" (" + wide(s->clientIp()) + L")";
    std::wstring reason = s->stopReason();
    {
        std::lock_guard<std::mutex> lk(activeMx_);
        if (active_.get() == s) active_.reset();
        slotBusy_ = false;
    }
    activeCv_.notify_all();
    ServerEvent ev;
    ev.type = ServerEventType::SessionEnded;
    ev.text = label;
    ev.detail = reason;
    postEvent(std::move(ev));
    log(0, L"Sessão encerrada com " + label + L": " + reason);
}

bool Server::isLocked(const std::string& ip, uint64_t& waitMs) {
    std::lock_guard<std::mutex> lk(lockMx_);
    auto it = failures_.find(ip);
    if (it == failures_.end()) return false;
    uint64_t now = net::nowMs();
    if (it->second.until > now) { waitMs = it->second.until - now; return true; }
    return false;
}

void Server::clearFailures(const std::string& ip) {
    std::lock_guard<std::mutex> lk(lockMx_);
    failures_.erase(ip);
}

std::shared_ptr<Session> Server::activeSession() const {
    std::lock_guard<std::mutex> lk(activeMx_);
    return active_;
}

bool Server::hasClient() const { return activeSession() != nullptr; }

std::wstring Server::clientName() const {
    auto s = activeSession();
    return s ? s->clientName() : L"";
}

std::wstring Server::clientIp() const {
    auto s = activeSession();
    return s ? wide(s->clientIp()) : L"";
}

int Server::latencyMs() const {
    auto s = activeSession();
    return s ? s->latencyMs() : -1;
}

uint64_t Server::sessionStartMs() const {
    auto s = activeSession();
    return s ? s->startMs() : 0;
}

int Server::currentTarget() const {
    auto s = activeSession();
    return s ? s->targetIndex() : -1;
}

uint32_t Server::sessionTargetsCount() const {
    auto s = activeSession();
    return s ? uint32_t(s->targetCount()) : 0;
}

std::wstring Server::sessionTargetLabel(int idx) const {
    auto s = activeSession();
    return s ? s->targetLabel(idx) : L"";
}

bool Server::sendClipboardUtf8(const std::string& text) {
    auto s = activeSession();
    return s ? s->sendClipboardUtf8(text) : false;
}

bool Server::queueOutgoingFile(const std::wstring& path, std::wstring& err) {
    auto s = activeSession();
    if (!s) { err = L"Sem cliente conectado."; return false; }
    return s->queueOutgoingFile(path, err);
}

void Server::disconnectActive(const std::wstring& reason) {
    auto s = activeSession();
    if (s) s->requestStop(reason);
}

std::vector<CaptureTarget> Server::targetsCopy() const {
    std::lock_guard<std::mutex> lk(targetsMx_);
    return targets_;
}
