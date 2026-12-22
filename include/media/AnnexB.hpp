#ifndef RECORD_DEVICE_APP_MEDIA_ANNEX_B_HPP
#define RECORD_DEVICE_APP_MEDIA_ANNEX_B_HPP

#include "media/MediaPacket.hpp"

#include <cstddef>
#include <cstdint>

namespace media {

// 判断一包 H.264/H.265 码流是不是关键帧。
// 码流由起始码 00 00 01 分隔成多个 NAL 单元，前面可能是参数头，看第一个图像单元的类型即可。
inline bool isKeyframe(const void *data, std::size_t size, VideoCodec codec)
{
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; bytes && i + 3U < size; ++i) {
        if (bytes[i] != 0U || bytes[i + 1U] != 0U || bytes[i + 2U] != 1U) {
            continue;
        }
        const std::uint8_t header = bytes[i + 3U];
        if (codec == VideoCodec::H265) {
            const unsigned type = (header >> 1U) & 0x3FU;
            if (type < 32U) {  // 0～31 是图像数据，其中 16～21 可以独立解码
                return type >= 16U && type <= 21U;
            }
        } else {
            const unsigned type = header & 0x1FU;
            if (type >= 1U && type <= 5U) {  // 1～5 是图像数据，5 是 IDR
                return type == 5U;
            }
        }
        i += 3U;
    }
    return false;
}

}  // namespace media

#endif
