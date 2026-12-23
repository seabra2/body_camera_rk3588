#ifndef RECORD_DEVICE_APP_NODES_AUDIO_CAPTURE_NODE_HPP
#define RECORD_DEVICE_APP_NODES_AUDIO_CAPTURE_NODE_HPP

#include "nodes/ProcessNode.hpp"
#include "nodes/TimedPacket.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace nodes {

struct AudioCaptureConfig {
    std::string device = "plughw:CARD=rockchipes8388,DEV=0";
    std::string ffmpeg = "ffmpeg";
    std::string bitrate = "64k";
    std::uint32_t sample_rate = 16000;
    std::uint32_t channels = 1;
    std::uint32_t period_time_us = 250000;
    std::uint32_t buffer_time_us = 2000000;
    std::uint32_t avail_min_us = 250000;
    int offset_ms = 0;           // 声音比画面早时用正数推后，晚时用负数提前
    int idle_timeout_ms = 5000;  // 这么久没有数据就认为麦克风出了问题
};

// 麦克风采集和 AAC 编码：arecord | ffmpeg，逐帧回调，每帧带有录音时刻。回调在内部线程中执行。
class AudioCaptureNode {
public:
    using FrameCallback = std::function<void(const TimedPacket &)>;
    using EndCallback = std::function<void()>;

    ~AudioCaptureNode();

    // on_end 在最后一帧之后调用一次，无论是正常停止还是出错。启动失败时不会调用。
    bool start(const AudioCaptureConfig &config, FrameCallback on_frame, EndCallback on_end);
    // 停止录音，等已录到的声音全部编码、回调完再返回
    void stop();
    bool failed() const { return failed_.load(); }

private:
    void run();

    AudioCaptureConfig config_;
    FrameCallback on_frame_;
    EndCallback on_end_;
    ProcessNode recorder_;
    ProcessNode encoder_;
    UniqueFd aac_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> failed_{false};
};

}  // namespace nodes

#endif
