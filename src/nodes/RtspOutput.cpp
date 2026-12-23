#include "nodes/RtspOutput.hpp"

#include <chrono>
#include <cstdio>

namespace nodes {

namespace {

using std::chrono::milliseconds;

// ffmpeg 存活这么久，并且一直在读走数据，才认为推流成功。只看存活不够：
// 密码错误时服务器可能过几秒才断开，这期间 ffmpeg 停在建立连接这一步，不读数据。
constexpr milliseconds kStableTime{3000};
constexpr int kDrainedChecks = 2;  // 连续这么多次检查时数据都已读完
constexpr milliseconds kCheckInterval{200};
constexpr int kFinishTimeoutMs = 2000;

}  // namespace

RtspOutput::~RtspOutput()
{
    stop();
}

void RtspOutput::start(const FfmpegMuxerConfig &config, std::size_t max_queued_bytes, int retry_delay_ms)
{
    config_ = config;
    config_.rtsp = true;
    max_queued_bytes_ = max_queued_bytes;
    retry_delay_ms_ = retry_delay_ms;
    state_ = State::Connecting;
    thread_ = std::thread(&RtspOutput::run, this);
}

void RtspOutput::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        cv_.notify_all();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

void RtspOutput::write(const TimedPacket &packet)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || broken_ || (waiting_keyframe_ && !packet.keyframe)) {
        return;
    }
    waiting_keyframe_ = false;
    if (!active_->write(packet, 0)) {
        // 不丢掉几帧继续推：后面的画面要等下一个关键帧才能恢复，而且积压的数据已经过时。
        // 直接重连，从最新的关键帧开始，延迟不会越积越大。
        markBroken(active_->failed() ? "connection lost" : "server too slow");
    }
}

void RtspOutput::endAudio()
{
    std::lock_guard<std::mutex> lock(mutex_);
    config_.audio = false;
}

RtspOutput::State RtspOutput::state() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

const char *RtspOutput::stateName(State state)
{
    switch (state) {
    case State::Connecting:
        return "connecting";
    case State::Streaming:
        return "streaming";
    case State::Reconnecting:
        return "reconnecting";
    default:
        return "disabled";
    }
}

std::uint64_t RtspOutput::reconnects() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return reconnects_;
}

void RtspOutput::markBroken(const char *reason)
{
    std::fprintf(stderr, "record_app: rtsp output interrupted: %s\n", reason);
    broken_ = true;
    cv_.notify_all();
}

void RtspOutput::run()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        const FfmpegMuxerConfig config = config_;
        lock.unlock();
        FfmpegMuxer muxer(max_queued_bytes_);
        const bool started = muxer.start(config);
        lock.lock();

        if (started) {
            const auto started_at = std::chrono::steady_clock::now();
            active_ = &muxer;
            waiting_keyframe_ = true;
            broken_ = false;
            int drained_checks = 0;
            while (!stopping_ && !broken_) {
                cv_.wait_for(lock, kCheckInterval);
                if (!stopping_ && !broken_ && !muxer.running()) {
                    markBroken("ffmpeg exited");
                }
                drained_checks = !waiting_keyframe_ && muxer.unreadBytes() == 0U ? drained_checks + 1 : 0;
                if (!broken_ && drained_checks >= kDrainedChecks && std::chrono::steady_clock::now() - started_at >= kStableTime) {
                    state_ = State::Streaming;
                }
            }
            active_ = nullptr;
        }

        const bool graceful = stopping_ && started && !broken_;
        if (!stopping_) {
            state_ = State::Reconnecting;
            ++reconnects_;
        }
        lock.unlock();
        // 结束旧进程可能要等几秒，不能占着锁，否则会拖住编码线程
        if (graceful) {
            muxer.finish(kFinishTimeoutMs);
        } else {
            muxer.abort();
        }
        lock.lock();
        cv_.wait_for(lock, milliseconds(retry_delay_ms_), [this]() { return stopping_; });
    }
    state_ = State::Disabled;
}

}  // namespace nodes
