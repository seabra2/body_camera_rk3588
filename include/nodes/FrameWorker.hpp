#ifndef RECORD_DEVICE_APP_NODES_FRAME_WORKER_HPP
#define RECORD_DEVICE_APP_NODES_FRAME_WORKER_HPP

#include "nodes/FramePool.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace nodes {

// 采集之后的一条处理分支：一个有界队列加一个线程。录像、预览、AI 各用一个，互不影响。
class FrameWorker {
public:
    // 队列满时怎么办
    enum class WhenFull {
        Wait,        // 等待，不丢帧，用于录像
        DropOldest,  // 丢掉最旧的一帧，不拖慢采集，用于预览和 AI
    };

    // 处理一帧。返回 false 或抛出异常表示这条分支失败，不再处理后面的帧。
    using Handler = std::function<bool(const media::MediaFrame &frame, bool is_last)>;

    struct Stats {
        std::uint64_t processed = 0;
        std::uint64_t dropped = 0;
        std::size_t max_depth = 0;
        std::uint64_t waits = 0;   // 采集线程因队列满而等待的次数
        double max_wait_ms = 0.0;  // 采集线程因队列满而等待的最长时间
    };

    FrameWorker(std::string name, std::size_t capacity, WhenFull when_full);
    ~FrameWorker();

    FrameWorker(const FrameWorker &) = delete;
    FrameWorker &operator=(const FrameWorker &) = delete;

    void start(Handler handler);
    // 返回 false 表示这条分支已经失败或结束
    bool push(FramePtr frame);
    // 处理完队列里剩余的帧，然后等线程结束。返回这条分支是否一直正常。
    // timeout_ms 不小于 0 时最多等这么久，到时间还没结束就算这条分支失败，stuck() 变为 true。
    bool finish(int timeout_ms = -1);

    bool failed() const;
    // finish 超时，线程还卡在处理函数里。线程无法强制结束，析构仍会一直等，调用方只能直接结束进程。
    bool stuck() const;
    Stats stats() const;
    const std::string &name() const { return name_; }

private:
    void run();

    const std::string name_;
    const std::size_t capacity_;
    const WhenFull when_full_;
    Handler handler_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<FramePtr> queue_;
    bool closed_ = false;
    bool failed_ = false;
    bool done_ = false;       // 线程已经处理完，不再调用处理函数
    bool timed_out_ = false;  // finish 等到超时
    Stats stats_;
};

}  // namespace nodes

#endif
