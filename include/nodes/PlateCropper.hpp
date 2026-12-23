#ifndef RECORD_DEVICE_APP_NODES_PLATE_CROPPER_HPP
#define RECORD_DEVICE_APP_NODES_PLATE_CROPPER_HPP

#include "media/MediaFrame.hpp"
#include "nodes/AiDetection.hpp"

#include <cstdint>
#include <vector>

namespace nodes {

// 从 NV12 原画面中取出车牌，拉正后缩放到识别模型的输入尺寸，输出 BGR（识别模型训练时用的就是 BGR）。
// 双层车牌把上下两行左右拼成一行。
//
// 直接从原画面取，不用检测时缩小过的图，否则远处的车牌会丢失细节。
class PlateCropper {
public:
    PlateCropper(std::uint32_t width, std::uint32_t height);

    // 返回 width * height * 3 字节，下次调用前有效。角点不能构成四边形或太小时返回空指针。
    // frame 必须是完整的 NV12 画面。
    const std::uint8_t *crop(const media::MediaFrame &frame, const Corners &corners, bool double_line);

private:
    std::uint32_t width_;
    std::uint32_t height_;
    std::vector<std::uint8_t> bgr_;
};

}  // namespace nodes

#endif
