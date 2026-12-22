#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

// One worker thread with at most one job in flight. Everything the job touches belongs to it until wait() returns.
class Lane {
public:
    Lane() : th_([this] { loop(); }) {}
    ~Lane() {
        {
            std::lock_guard<std::mutex> lk(mx_);
            stop_ = true;
        }
        cv_.notify_all();
        th_.join();
    }
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;

    void post(std::function<void()> job) {
        std::unique_lock<std::mutex> lk(mx_);
        cv_.wait(lk, [&] { return !busy_; });
        job_ = std::move(job);
        busy_ = true;
        cv_.notify_all();
    }
    void wait() {
        std::unique_lock<std::mutex> lk(mx_);
        cv_.wait(lk, [&] { return !busy_; });
    }
    void run(std::function<void()> job) { post(std::move(job)); wait(); }
    bool idle() {
        std::lock_guard<std::mutex> lk(mx_);
        return !busy_;
    }

private:
    void loop() {
        std::unique_lock<std::mutex> lk(mx_);
        for (;;) {
            cv_.wait(lk, [&] { return stop_ || busy_; });
            if (!busy_) return;
            lk.unlock();
            job_();
            lk.lock();
            job_ = nullptr;
            busy_ = false;
            cv_.notify_all();
        }
    }

    std::mutex mx_;
    std::condition_variable cv_;
    std::function<void()> job_;
    bool busy_ = false, stop_ = false;
    std::thread th_; // last: starts when the rest is ready
};
