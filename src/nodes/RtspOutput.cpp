#include "nodes/RtspOutput.hpp"

#include <chrono>
#include <cstdio>

namespace nodes {

namespace {

using std::chrono::milliseconds;

// ffmpeg 存活这么久才认为推流成功；连接被拒绝时它很快就会退出
constexpr milliseconds kStableTime{3000};
constexpr milliseconds kCheckInterval{200};
constexpr int kFinishTimeoutMs = 2000;

}  // namespace

RtspOutput::~RtspOutput()
{
    stop();
}

void RtspOutput::start(const FfmpegMuxerConfig &config, std::size_t max_video_bytes, int retry_delay_ms)
{
    config_ = config;
    config_.rtsp = true;
    max_video_bytes_ = max_video_bytes;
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

void RtspOutput::writeVideo(const PacketBuffer &packet, bool keyframe)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || broken_ || (waiting_keyframe_ && !keyframe)) {
        return;
    }
    waiting_keyframe_ = false;
    if (!active_->video().push(packet, 0)) {
        // 不丢掉中间几帧继续推：裸码流没有时间戳，丢帧后音画会一直错开。直接重连最干净。
        markBroken(active_->video().failed() ? "connection lost" : "server too slow");
    }
}

void RtspOutput::writeAudio(const PacketBuffer &packet)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || broken_ || waiting_keyframe_ || !config_.audio) {
        return;
    }
    if (!active_->audio().push(packet, 0)) {
        markBroken("audio stalled");
    }
}

void RtspOutput::endAudio()
{
    std::lock_guard<std::mutex> lock(mutex_);
    config_.audio = false;
    if (active_) {
        active_->audio().requestFinish();
    }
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
        FfmpegMuxer muxer(max_video_bytes_);
        const bool started = muxer.start(config);
        lock.lock();

        if (started) {
            const auto started_at = std::chrono::steady_clock::now();
            if (config.audio && !config_.audio) {
                muxer.audio().requestFinish();  // 启动期间音频刚好结束
            }
            active_ = &muxer;
            waiting_keyframe_ = true;
            broken_ = false;
            while (!stopping_ && !broken_) {
                cv_.wait_for(lock, kCheckInterval);
                if (!stopping_ && !broken_ && !muxer.running()) {
                    markBroken("ffmpeg exited");
                }
                if (!broken_ && !waiting_keyframe_ && std::chrono::steady_clock::now() - started_at >= kStableTime) {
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
