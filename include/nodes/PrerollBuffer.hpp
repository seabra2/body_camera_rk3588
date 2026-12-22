#ifndef RECORD_DEVICE_APP_NODES_PREROLL_BUFFER_HPP
#define RECORD_DEVICE_APP_NODES_PREROLL_BUFFER_HPP

#include "nodes/PacketWriter.hpp"

#include <chrono>
#include <cstddef>
#include <deque>
#include <vector>

namespace nodes {

// 预录缓冲：在内存中保留最近几秒编码后的画面和声音。
//
// 画面只能从关键帧开始播放，所以按整组（两个关键帧之间）丢弃，实际保留的时长会比要求的多出不到一组。
// 不是线程安全的，由调用方加锁。
class PrerollBuffer {
public:
    using Clock = std::chrono::steady_clock;

    struct Content {
        std::vector<PacketBuffer> video;  // 从关键帧开始
        std::vector<PacketBuffer> audio;  // 从同一时刻开始
        std::chrono::milliseconds duration{0};
    };

    PrerollBuffer() = default;
    // max_bytes 限制画面占用的内存，超过时保留的时长会变短。audio_frame 是一帧声音的时长
    PrerollBuffer(std::chrono::milliseconds keep, std::size_t max_bytes, std::chrono::microseconds audio_frame);

    // now 是数据到达的时刻
    void addVideo(const PacketBuffer &packet, bool keyframe, Clock::time_point now);
    void addAudio(const PacketBuffer &packet, Clock::time_point now);
    // 取出全部内容并清空
    Content take(Clock::time_point now);

private:
    struct Entry {
        PacketBuffer packet;
        Clock::time_point time;
        bool keyframe = false;
    };

    void trimVideo(Clock::time_point now);
    void trimAudio(Clock::time_point now);

    std::chrono::milliseconds keep_{0};
    std::size_t max_bytes_ = 0;
    std::chrono::microseconds audio_frame_{0};
    std::deque<Entry> video_;
    std::deque<Entry> audio_;
    std::size_t video_bytes_ = 0;
};

}  // namespace nodes

#endif
