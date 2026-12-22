#include "nodes/Letterbox.hpp"

#include <algorithm>
#include <cerrno>
#include <linux/videodev2.h>

namespace nodes {

namespace {

constexpr std::uint8_t kPadding = 114;  // YOLOv5 训练时补边用的灰色

std::uint8_t clampToByte(int value)
{
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

// 缩放后的边长：取偶数，且不超出模型输入
std::uint32_t scaledSize(std::uint32_t size, double scale, std::uint32_t limit)
{
    const auto rounded = static_cast<std::uint32_t>(size * scale / 2.0 + 0.5) * 2U;
    return std::clamp(rounded, 2U, limit);
}

}  // namespace

bool Letterbox::open(const media::MediaFrame &source_format, std::uint32_t width, std::uint32_t height)
{
    if (source_format.format != V4L2_PIX_FMT_NV12) {
        errno = ENOTSUP;
        return false;
    }
    if (source_format.width == 0U || source_format.height == 0U || width == 0U || height == 0U || width % 2U != 0U ||
        height % 2U != 0U) {
        errno = EINVAL;
        return false;
    }

    const double scale = std::min(static_cast<double>(width) / source_format.width,
                                  static_cast<double>(height) / source_format.height);
    const std::uint32_t scaled_width = scaledSize(source_format.width, scale, width);
    const std::uint32_t scaled_height = scaledSize(source_format.height, scale, height);

    transform_ = {};
    transform_.input_width = static_cast<std::int32_t>(source_format.width);
    transform_.input_height = static_cast<std::int32_t>(source_format.height);
    transform_.output_width = static_cast<std::int32_t>(scaled_width);
    transform_.output_height = static_cast<std::int32_t>(scaled_height);
    if (nv12_transform_prepare(&transform_) != 0) {
        return false;
    }

    width_ = width;
    map_.left = static_cast<float>((width - scaled_width) / 2U);
    map_.top = static_cast<float>((height - scaled_height) / 2U);
    map_.scale_x = static_cast<float>(source_format.width) / static_cast<float>(scaled_width);
    map_.scale_y = static_cast<float>(source_format.height) / static_cast<float>(scaled_height);
    map_.source_width = source_format.width;
    map_.source_height = source_format.height;
    scaled_.resize(static_cast<std::size_t>(scaled_width) * scaled_height * 3U / 2U);
    rgb_.assign(static_cast<std::size_t>(width) * height * 3U, kPadding);
    return true;
}

const std::uint8_t *Letterbox::convert(const media::MediaFrame &frame)
{
    const std::size_t required = static_cast<std::size_t>(frame.stride_y) * frame.height +
                                 static_cast<std::size_t>(frame.stride_uv) * (frame.height / 2U);
    if (rgb_.empty() || !frame.data || frame.format != V4L2_PIX_FMT_NV12 || frame.width != map_.source_width ||
        frame.height != map_.source_height || frame.stride_y < frame.width || frame.stride_uv < frame.width ||
        frame.size < required) {
        errno = EINVAL;
        return nullptr;
    }
    nv12_transform_run_cpu(&transform_, static_cast<const std::uint8_t *>(frame.data), frame.stride_y, frame.stride_uv,
                           scaled_.data());

    // 灰边在 open 时已经填好，这里只写中间的画面
    const auto columns = static_cast<std::size_t>(transform_.output_width);
    const auto rows = static_cast<std::size_t>(transform_.output_height);
    const std::uint8_t *const uv_plane = scaled_.data() + columns * rows;
    for (std::size_t row = 0; row < rows; ++row) {
        const std::uint8_t *const y = scaled_.data() + row * columns;
        const std::uint8_t *const uv = uv_plane + row / 2U * columns;
        std::uint8_t *out =
            rgb_.data() + ((row + static_cast<std::size_t>(map_.top)) * width_ + static_cast<std::size_t>(map_.left)) * 3U;
        for (std::size_t x = 0; x < columns; ++x) {
            // BT.601 有限范围，系数放大 256 倍
            const int luma = 298 * (y[x] - 16) + 128;
            const int u = uv[x & ~std::size_t{1}] - 128;
            const int v = uv[x | 1U] - 128;
            *out++ = clampToByte((luma + 409 * v) >> 8);
            *out++ = clampToByte((luma - 100 * u - 208 * v) >> 8);
            *out++ = clampToByte((luma + 516 * u) >> 8);
        }
    }
    return rgb_.data();
}

}  // namespace nodes
