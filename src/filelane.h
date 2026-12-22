#pragma once
#include "net.h"
#include "protocol.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Handles received file messages in order on a separate thread, so disk writes never delay input or video.
class FileLane {
public:
    using Handler = std::function<void(uint16_t type, std::vector<uint8_t>& payload)>;
    ~FileLane() { stop(); }

    void start(Handler h) {
        handler_ = std::move(h);
        stop_ = false;
        thread_ = std::thread([this] { loop(); });
    }

    // Blocks only when far behind (peers without flow control and a slow disk).
    void push(uint16_t type, std::vector<uint8_t>&& payload) {
        std::unique_lock<std::mutex> lk(mx_);
        cv_.wait(lk, [this] { return stop_ || queued_ < kMaxQueued; });
        if (stop_) return;
        queued_ += payload.size();
        items_.push_back({ type, std::move(payload) });
        cv_.notify_all();
    }

    // Finishes what was already received, then ends the thread.
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    static constexpr size_t kMaxQueued = 32u * 1024u * 1024u;
    struct Item { uint16_t type; std::vector<uint8_t> payload; };

    void loop() {
        std::unique_lock<std::mutex> lk(mx_);
        for (;;) {
            cv_.wait(lk, [this] { return stop_ || !items_.empty(); });
            if (items_.empty()) return;
            Item it = std::move(items_.front());
            items_.pop_front();
            queued_ -= it.payload.size();
            cv_.notify_all();
            lk.unlock();
            handler_(it.type, it.payload);
            lk.lock();
        }
    }

    Handler handler_;
    std::thread thread_;
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<Item> items_;
    size_t queued_ = 0;
    bool stop_ = true;
};

// Limits file data in flight. Files share one TCP connection with input and video, so whatever is queued ahead
// becomes lag; the window grows while acknowledgements stay quick and shrinks as soon as they take longer.
class FileWindow {
public:
    void enable(bool v) { enabled_ = v; }

    size_t chunkSize() {
        if (!enabled_) return proto::kFileChunk;
        std::lock_guard<std::mutex> lk(mx_);
        return std::clamp<size_t>(window_ / 4, 16u * 1024u, proto::kFileChunk);
    }

    // Waits until n more bytes may be sent. Returns false when alive becomes false.
    bool acquire(size_t n, const std::atomic<bool>& alive) {
        if (!enabled_) return alive.load();
        std::unique_lock<std::mutex> lk(mx_);
        while (alive.load() && inFlight_ > 0 && inFlight_ + n > window_) cv_.wait_for(lk, std::chrono::milliseconds(50));
        if (!alive.load()) return false;
        inFlight_ += n;
        sent_.push_back({ n, net::nowUs() });
        return true;
    }

    // Same without waiting. Always lets one item through when nothing is in flight.
    bool tryAcquire(size_t n) {
        std::lock_guard<std::mutex> lk(mx_);
        if (inFlight_ > 0 && inFlight_ + n > window_) return false;
        inFlight_ += n;
        sent_.push_back({ n, net::nowUs() });
        return true;
    }

    size_t room() {
        std::lock_guard<std::mutex> lk(mx_);
        return inFlight_ == 0 ? window_ : (inFlight_ < window_ ? window_ - inFlight_ : 0);
    }

    // Forgets what is in flight (its acknowledgements will not be matched any more).
    void forget() {
        std::lock_guard<std::mutex> lk(mx_);
        sent_.clear();
        inFlight_ = 0;
    }

    void onAck() {
        std::lock_guard<std::mutex> lk(mx_);
        if (sent_.empty()) return;
        const uint64_t now = net::nowUs();
        const uint64_t rtt = now - sent_.front().us;
        inFlight_ -= sent_.front().bytes;
        sent_.pop_front();
        base_ = std::min(base_, rtt);
        if (rtt > base_ + kTargetQueueUs) {
            if (now - lastCut_ > rtt) { // at most once per round trip
                window_ = std::max<size_t>(kMinWindow, window_ * 7 / 10);
                lastCut_ = now;
            }
        } else {
            window_ = std::min<size_t>(kMaxWindow, window_ + 16u * 1024u);
        }
        cv_.notify_all();
    }

private:
    static constexpr uint64_t kTargetQueueUs = 30000;
    static constexpr size_t kMinWindow = 32u * 1024u, kMaxWindow = 4u * 1024u * 1024u;
    struct Sent { size_t bytes; uint64_t us; };
    std::atomic<bool> enabled_{false};
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<Sent> sent_;
    size_t inFlight_ = 0, window_ = 128u * 1024u;
    uint64_t base_ = UINT64_MAX, lastCut_ = 0;
};
