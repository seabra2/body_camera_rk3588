#ifndef RECORD_DEVICE_APP_NODES_PREROLL_BUFFER_HPP
#define RECORD_DEVICE_APP_NODES_PREROLL_BUFFER_HPP

#include "nodes/TimedPacket.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace nodes {

// 预录缓冲：在内存中保留最近几秒编码后的画面和声音。
//
// 画面只能从关键帧开始播放，所以按整组（两个关键帧之间）丢弃，实际保留的时长会比要求的多出不到一组。
// 不是线程安全的，由调用方加锁。
class PrerollBuffer {
public:
    PrerollBuffer() = default;
    // max_bytes 限制画面占用的内存，超过时保留的时长会变短
    PrerollBuffer(std::int64_t keep_us, std::size_t max_bytes);

    void add(const TimedPacket &packet);
    // 取出全部内容并清空。画面和声音按时间排列，第一项是关键帧
    std::vector<TimedPacket> take();

private:
    void trim();

    std::int64_t keep_us_ = 0;
    std::size_t max_bytes_ = 0;
    std::deque<TimedPacket> video_;
    std::deque<TimedPacket> audio_;
    std::size_t video_bytes_ = 0;
};

}  // namespace nodes

#endif
