#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <map>
#include <cstdint>
#include "capture.h"
#include "events.h"

struct ServerOptions {
    uint16_t port = 47890;
    std::string password;
    bool requireApproval = false;
    int monitorConfig = -1; // -1 = all monitors, otherwise physical monitor index
    int fps = 30;
    bool clipboard = true;  // share clipboard text with the client
    bool keepAwake = true;  // keep the PC and display on while the server waits (always on during a session)
    bool nativeResolution = false; // stream screens larger than 1920x1080 without downscaling
    bool sharp = true; // lossless picture wherever the screen is still or changes little (CAD, text)
    bool gpuEncode = false; // encode on the video card: less CPU, some more delay
    bool hevc = false; // H.265 when both video cards can: less data for moving pictures
};

class Session;

class Server {
public:
    Server();
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool start(const ServerOptions& opt, HWND notify, std::wstring& err);
    void stop();
    bool isRunning() const { return running_.load(); }

    void postEvent(ServerEvent&& ev);

    // Access to the active session (thread-safe snapshots).
    std::shared_ptr<Session> activeSession() const;
    bool hasClient() const;
    std::wstring clientName() const;
    std::wstring clientIp() const;
    int latencyMs() const;
    uint64_t sessionStartMs() const;
    int currentTarget() const;
    uint32_t sessionTargetsCount() const;
    std::wstring sessionTargetLabel(int idx) const;

    bool sendClipboardUtf8(const std::string& text);
    bool queueOutgoingFile(const std::wstring& path, std::wstring& err);
    void disconnectActive(const std::wstring& reason = L"Conexão encerrada pelo computador.");
    void setRequireApproval(bool v) { requireApproval_ = v; }
    void setPassword(const std::string& password);
    void setClipboardEnabled(bool v) { clipboard_ = v; }
    void setGpuEncode(bool v) { gpuEncode_ = v; } // applies to the current session too
    void setHevc(bool v) { hevc_ = v; } // same
    void setSharp(bool v) { sharp_ = v; } // same
    void setNativeResolution(bool v) { nativeRes_ = v; } // same
    void setKeepAwake(bool v); // UI thread (the execution state belongs to the calling thread)

    std::vector<CaptureTarget> targetsCopy() const;

private:
    friend class Session;
    void acceptLoop();
    void handleConnection(SOCKET sock, sockaddr_in addr);
    void onSessionEnded(Session* s);
    void releaseSlot();
    void log(int level, const std::wstring& text);
    bool isLocked(const std::string& ip, uint64_t& waitMs);
    // Re-reads the monitors; returns true when the capture targets changed.
    bool refreshTargets(std::vector<CaptureTarget>& out, int& initialTarget);
    bool askApproval(const std::wstring& clientName, const std::wstring& ip);
    void clearFailures(const std::string& ip);

    SOCKET listen_ = INVALID_SOCKET;
    std::thread acceptThread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> requireApproval_{false};
    std::atomic<bool> gpuEncode_{false};
    std::atomic<bool> hevc_{false};
    std::atomic<bool> nativeRes_{false};
    std::atomic<bool> sharp_{true};
    std::atomic<bool> clipboard_{true};
    ServerOptions opt_;
    HWND notify_ = nullptr;
    mutable std::mutex notifyMx_;

    mutable std::mutex activeMx_;
    std::condition_variable activeCv_;
    std::shared_ptr<Session> active_;
    std::atomic<bool> slotBusy_{false};

    uint32_t pending_ = 0;
    std::vector<SOCKET> pendingSockets_;
    std::map<std::string, int> preAuth_; // unauthenticated connections per IP (activeMx_)
    int preAuthTotal_ = 0;

    std::mutex lockMx_;
    struct FailInfo { int fails = 0; uint64_t until = 0; };
    std::map<std::string, FailInfo> failures_;

    mutable std::mutex passwordMx_;
    std::string password_;

    mutable std::mutex targetsMx_;
    std::vector<CaptureTarget> targets_;
    int initialTarget_ = 0;
};
