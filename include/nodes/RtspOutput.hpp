#ifndef RECORD_DEVICE_APP_NODES_RTSP_OUTPUT_HPP
#define RECORD_DEVICE_APP_NODES_RTSP_OUTPUT_HPP

#include "nodes/FfmpegMuxer.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace nodes {

// RTSP 推流。写入从不阻塞，也不向调用方报错：断线、服务器卡住或 ffmpeg 退出时，
// 由自己的线程结束旧连接，等待一会儿后重连，再从下一个关键帧开始推送。
class RtspOutput {
public:
    enum class State { Disabled, Connecting, Streaming, Reconnecting };

    RtspOutput() = default;
    ~RtspOutput();

    void start(const FfmpegMuxerConfig &config, std::size_t max_video_bytes, int retry_delay_ms);
    void stop();

    void writeVideo(const PacketBuffer &packet, bool keyframe);
    void writeAudio(const PacketBuffer &packet);
    // 音频中途结束：当前连接的音轨收尾，之后重连只推视频
    void endAudio();

    State state() const;
    static const char *stateName(State state);
    std::uint64_t reconnects() const;

private:
    void run();
    void markBroken(const char *reason);

    FfmpegMuxerConfig config_;
    int retry_delay_ms_ = 0;
    std::size_t max_video_bytes_ = 0;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    FfmpegMuxer *active_ = nullptr;  // 只在持有 mutex_ 时使用，由 run() 所有
    bool waiting_keyframe_ = true;
    bool broken_ = false;
    bool stopping_ = false;
    State state_ = State::Disabled;
    std::uint64_t reconnects_ = 0;
};

}  // namespace nodes

#endif
