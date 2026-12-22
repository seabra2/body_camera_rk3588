#ifndef RECORD_DEVICE_APP_NODES_LETTERBOX_HPP
#define RECORD_DEVICE_APP_NODES_LETTERBOX_HPP

#include "media/MediaFrame.hpp"

#include <cstdint>
#include <vector>

extern "C" {
#include "min_demo/nv12_transform.h"
}

namespace nodes {

// 模型输入坐标和原画面坐标的换算关系：原坐标 = (输入坐标 - left) * scale_x
struct LetterboxMap {
    float left = 0.0F;
    float top = 0.0F;
    float scale_x = 1.0F;
    float scale_y = 1.0F;
    std::uint32_t source_width = 0;
    std::uint32_t source_height = 0;
};

// 把 NV12 画面等比缩放到模型的输入尺寸，四周补灰边，输出 RGB。
//
// 先在 NV12 上缩小再转 RGB，所以颜色转换只处理缩小后的像素。
class Letterbox {
public:
    // 宽高必须是偶数。失败返回 false 并设置 errno。
    bool open(const media::MediaFrame &source_format, std::uint32_t width, std::uint32_t height);
    // 返回 width * height * 3 字节的 RGB，下次调用前有效。画面和 open 时的格式不符则返回空指针。
    const std::uint8_t *convert(const media::MediaFrame &frame);

    const LetterboxMap &map() const { return map_; }

private:
    Nv12Transform transform_{};
    LetterboxMap map_;
    std::uint32_t width_ = 0;
    std::vector<std::uint8_t> scaled_;  // 缩小后的 NV12
    std::vector<std::uint8_t> rgb_;
};

}  // namespace nodes

#endif
