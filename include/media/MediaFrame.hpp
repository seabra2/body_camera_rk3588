#ifndef RECORD_DEVICE_APP_MEDIA_MEDIA_FRAME_HPP
#define RECORD_DEVICE_APP_MEDIA_MEDIA_FRAME_HPP

#include <cstddef>
#include <cstdint>

namespace media {

struct MediaFrame {
    void *data = nullptr;
    std::size_t size = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride_y = 0;
    std::uint32_t stride_uv = 0;
    std::uint32_t format = 0;
    std::int64_t pts_ms = 0;   // 从第一帧开始计时
    std::int64_t time_us = 0;  // 采集时刻，CLOCK_MONOTONIC
    std::uint64_t seq = 0;
    void *buffer = nullptr;  // 编码器能直接读取这一帧时，是它所在的 MPP 缓冲，否则为空
};

}  // namespace media

#endif
