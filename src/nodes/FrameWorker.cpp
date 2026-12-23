#include "nodes/FrameWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <utility>

namespace nodes {

FrameWorker::FrameWorker(std::string name, std::size_t capacity, WhenFull when_full)
    : name_(std::move(name)), capacity_(std::max<std::size_t>(capacity, 1U)), when_full_(when_full)
{
}

FrameWorker::~FrameWorker()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
    }
    finish();
}

void FrameWorker::start(Handler handler)
{
    handler_ = std::move(handler);
    thread_ = std::thread(&FrameWorker::run, this);
}

bool FrameWorker::push(FramePtr frame)
{
    FramePtr oldest;  // 在锁外释放
    std::unique_lock<std::mutex> lock(mutex_);

    if (!closed_ && queue_.size() >= capacity_) {
        if (when_full_ == WhenFull::Wait) {
            ++stats_.waits;
            const auto start = std::chrono::steady_clock::now();
            cv_.wait(lock, [this]() { return closed_ || queue_.size() < capacity_; });
            const std::chrono::duration<double, std::milli> waited = std::chrono::steady_clock::now() - start;
            stats_.max_wait_ms = std::max(stats_.max_wait_ms, waited.count());
        } else {
            oldest = std::move(queue_.front());
            queue_.pop_front();
            ++stats_.dropped;
        }
    }
    if (closed_) {
        return false;
    }
    queue_.push_back(std::move(frame));
    stats_.max_depth = std::max(stats_.max_depth, queue_.size());
    cv_.notify_all();
    return true;
}

bool FrameWorker::finish(int timeout_ms)
{
    {
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        cv_.notify_all();
        if (thread_.joinable() && timeout_ms >= 0 &&
            !cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() { return done_; })) {
            queue_.clear();
            failed_ = true;
            timed_out_ = true;
            return false;
        }
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    return !failed();
}

bool FrameWorker::failed() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_;
}

bool FrameWorker::stuck() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_ && !done_;
}

FrameWorker::Stats FrameWorker::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void FrameWorker::run()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        cv_.wait(lock, [this]() { return closed_ || !queue_.empty(); });
        if (queue_.empty()) {
            done_ = true;
            cv_.notify_all();
            return;
        }
        FramePtr frame = std::move(queue_.front());
        queue_.pop_front();
        cv_.notify_all();
        lock.unlock();

        bool ok = false;
        try {
            ok = handler_(frame->info, frame->is_last);
        } catch (const std::exception &error) {
            // 线程里漏出的异常会结束整个程序，连同录像一起中断
            std::fprintf(stderr, "record_app: %s: %s\n", name_.c_str(), error.what());
        }
        frame.reset();

        lock.lock();
        if (!ok) {
            failed_ = true;
            closed_ = true;
            queue_.clear();
            done_ = true;
            cv_.notify_all();
            return;
        }
        ++stats_.processed;
    }
}

}  // namespace nodes
