#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

// Process-wide worker threads for short per-frame jobs (color conversion, scaling, LZ4).
// Creating threads for every frame cost more than some of the jobs themselves.
class WorkPool {
public:
    static WorkPool& instance() {
        static WorkPool* pool = new WorkPool; // never destroyed: idle workers simply end with the process
        return *pool;
    }

    // Runs fn(0) .. fn(parts - 1), using the calling thread too. Returns when all parts are done.
    void run(int parts, const std::function<void(int)>& fn) {
        if (parts <= 1 || workers_ == 0) {
            for (int i = 0; i < parts; ++i) fn(i);
            return;
        }
        Job job{ fn, parts };
        {
            std::lock_guard<std::mutex> lk(mx_);
            jobs_.push_back(&job);
        }
        for (int i = 1; i < parts && i <= workers_; ++i) work_.notify_one();
        drain(job);
        std::unique_lock<std::mutex> lk(mx_);
        remove(&job);
        done_.wait(lk, [&] { return job.active == 0; });
    }

private:
    struct Job {
        const std::function<void(int)>& fn;
        int parts;
        std::atomic<int> next{0};
        int active = 0; // workers inside the job (mx_)
    };

    WorkPool() {
        const int hw = int(std::thread::hardware_concurrency());
        workers_ = std::clamp(hw - 1, 0, 7);
        for (int i = 0; i < workers_; ++i) std::thread([this] { loop(); }).detach();
    }

    static void drain(Job& job) {
        for (int i; (i = job.next.fetch_add(1)) < job.parts;) job.fn(i);
    }

    void remove(Job* job) {
        auto it = std::find(jobs_.begin(), jobs_.end(), job);
        if (it != jobs_.end()) jobs_.erase(it);
    }

    void loop() {
        std::unique_lock<std::mutex> lk(mx_);
        for (;;) {
            work_.wait(lk, [this] { return !jobs_.empty(); });
            Job* job = jobs_.front();
            ++job->active;
            lk.unlock();
            drain(*job);
            lk.lock();
            remove(job); // exhausted
            if (--job->active == 0) done_.notify_all();
        }
    }

    int workers_ = 0;
    std::mutex mx_;
    std::condition_variable work_, done_;
    std::deque<Job*> jobs_;
};
