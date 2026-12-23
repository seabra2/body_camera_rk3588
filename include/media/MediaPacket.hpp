#ifndef RECORD_DEVICE_APP_MEDIA_MEDIA_PACKET_HPP
#define RECORD_DEVICE_APP_MEDIA_MEDIA_PACKET_HPP

#include <cstddef>
#include <cstdint>

namespace media {

enum class VideoCodec {
    H264,
    H265,
};

struct EncodedVideoPacket {
    const void *data = nullptr;
    std::size_t size = 0;
    VideoCodec codec = VideoCodec::H264;
    std::int64_t pts_ms = 0;   // 从第一帧开始计时
    std::int64_t time_us = 0;  // 采集时刻，CLOCK_MONOTONIC
    std::uint64_t seq = 0;
    bool keyframe = false;
};

}  // namespace media

#endif
