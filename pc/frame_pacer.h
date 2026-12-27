#pragma once
#include <windows.h>
#include <timeapi.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include <stdint.h>

// Publishes decoded frames at a steady 60 Hz. A small queue absorbs USB/USB-mux
// jitter so DirectShow clients neither repeat nor skip frames.
class FramePacer {
public:
    using Writer = bool (*)(const uint8_t *, int, int);
    static const size_t kPrimeFrames = 2;
    static const size_t kMaxFrames = 3;

    explicit FramePacer(Writer writer) : writer_(writer) {
        thread_ = std::thread([this] { run(); });
    }
    ~FramePacer() { stop(); }
    FramePacer(const FramePacer &) = delete;
    FramePacer &operator=(const FramePacer &) = delete;

    void submit(std::vector<uint8_t> &pixels, int w, int h) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (stopping_) return;
        if (queue_.size() >= kMaxFrames) {
            if (spare_.empty()) spare_ = std::move(queue_.front().pixels);
            queue_.pop_front();
        }
        if (!spare_.empty()) {
            pixels.swap(spare_);
            queue_.push_back({std::move(spare_), w, h});
        } else {
            queue_.push_back({std::move(pixels), w, h});
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stopping_) return;
            stopping_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    uint64_t published() const { return published_.load(std::memory_order_relaxed); }

private:
    struct Pending {
        std::vector<uint8_t> pixels;
        int w;
        int h;
    };

    void run() {
        timeBeginPeriod(1);
        std::vector<uint8_t> local;
        bool started = false;
        auto next = std::chrono::steady_clock::now();
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / 60.0));
        for (;;) {
            int w = 0, h = 0;
            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait_until(lk, next);
                if (stopping_) break;
                if (!started && queue_.size() < kPrimeFrames) {
                    // Waiting for the first pair builds a one-frame jitter reserve.
                } else {
                    started = true;
                    if (!local.empty()) {
                        if (spare_.empty()) spare_.swap(local);
                        else local.clear();
                    }
                    if (!queue_.empty()) {
                        local.swap(queue_.front().pixels);
                        w = queue_.front().w;
                        h = queue_.front().h;
                        queue_.pop_front();
                    }
                }
            }
            if (w > 0 && h > 0 && (size_t)w * h * 3 == local.size()) {
                if (writer_(local.data(), w, h)) published_.fetch_add(1, std::memory_order_relaxed);
            }
            next += period;
            auto now = std::chrono::steady_clock::now();
            if (now - next > std::chrono::milliseconds(200)) next = now;
        }
        timeEndPeriod(1);
    }

    Writer writer_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    std::deque<Pending> queue_;
    std::vector<uint8_t> spare_;
    bool stopping_ = false;
    std::atomic<uint64_t> published_{0};
};
