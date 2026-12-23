#include "nodes/PlateCropper.hpp"

#include "nodes/YuvToRgb.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace nodes {

namespace {

// 把拉正后的车牌坐标换算到原画面：矩形的 4 个角正好对应 4 个角点（透视变换）
class Perspective {
public:
    // 矩形为 0 到 width-1、0 到 height-1
    Perspective(const Corners &corners, double width, double height)
    {
        const Point &p0 = corners[0];
        const Point &p1 = corners[1];
        const Point &p2 = corners[2];
        const Point &p3 = corners[3];
        const double dx1 = p1.x - p2.x;
        const double dy1 = p1.y - p2.y;
        const double dx2 = p3.x - p2.x;
        const double dy2 = p3.y - p2.y;
        const double sx = p0.x - p1.x + p2.x - p3.x;
        const double sy = p0.y - p1.y + p2.y - p3.y;
        const double area = dx1 * dy2 - dx2 * dy1;
        if (std::fabs(area) < 1e-6) {
            return;
        }
        const double g = (sx * dy2 - dx2 * sy) / area;
        const double h = (dx1 * sy - sx * dy1) / area;
        // 分母在 4 个角上都大于 0，中间就都大于 0；否则角点交叉或凹陷，不是正常的车牌
        valid_ = 1.0 + g > 1e-3 && 1.0 + h > 1e-3 && 1.0 + g + h > 1e-3;
        x_ = {(p1.x - p0.x + g * p1.x) / (width - 1.0), (p3.x - p0.x + h * p3.x) / (height - 1.0), p0.x};
        y_ = {(p1.y - p0.y + g * p1.y) / (width - 1.0), (p3.y - p0.y + h * p3.y) / (height - 1.0), p0.y};
        w_ = {g / (width - 1.0), h / (height - 1.0), 1.0};
    }

    bool valid() const { return valid_; }

    Point map(double x, double y) const
    {
        const auto value = [&](const Row &row) { return row.x * x + row.y * y + row.constant; };
        const double w = value(w_);
        return {static_cast<float>(value(x_) / w), static_cast<float>(value(y_) / w)};
    }

private:
    struct Row {
        double x, y, constant;
    };
    Row x_{};
    Row y_{};
    Row w_{};
    bool valid_ = false;
};

// 一个平面，pixel_step 为相邻像素的间隔。超出边界时取边上的像素
struct Plane {
    const std::uint8_t *data;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride;
    std::uint32_t pixel_step;

    // 双线性插值
    int sample(float x, float y) const
    {
        x = std::clamp(x, 0.0F, static_cast<float>(width - 1U));
        y = std::clamp(y, 0.0F, static_cast<float>(height - 1U));
        const auto x0 = static_cast<std::uint32_t>(x);
        const auto y0 = static_cast<std::uint32_t>(y);
        const std::uint32_t x1 = std::min(x0 + 1U, width - 1U);
        const std::uint32_t y1 = std::min(y0 + 1U, height - 1U);
        const float fx = x - static_cast<float>(x0);
        const float fy = y - static_cast<float>(y0);
        const auto at = [this](std::uint32_t column, std::uint32_t row) {
            return static_cast<float>(data[static_cast<std::size_t>(row) * stride + static_cast<std::size_t>(column) * pixel_step]);
        };
        const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * fx;
        const float bottom = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * fx;
        return static_cast<int>(top + (bottom - top) * fy + 0.5F);
    }
};

float distance(const Point &a, const Point &b)
{
    return std::hypot(a.x - b.x, a.y - b.y);
}

}  // namespace

PlateCropper::PlateCropper(std::uint32_t width, std::uint32_t height)
    : width_(width), height_(height), bgr_(static_cast<std::size_t>(width) * height * 3U)
{
}

const std::uint8_t *PlateCropper::crop(const media::MediaFrame &frame, const Corners &corners, bool double_line)
{
    // 拉正后的尺寸取两条对边中较长的
    const auto plate_width = static_cast<int>(std::max(distance(corners[0], corners[1]), distance(corners[3], corners[2])));
    const auto plate_height = static_cast<int>(std::max(distance(corners[0], corners[3]), distance(corners[1], corners[2])));
    if (plate_width < 2 || plate_height < 2) {
        return nullptr;
    }
    const Perspective perspective(corners, plate_width, plate_height);
    if (!perspective.valid()) {
        return nullptr;
    }

    const auto *const data = static_cast<const std::uint8_t *>(frame.data);
    const std::uint8_t *const uv = data + static_cast<std::size_t>(frame.stride_y) * frame.height;
    const Plane y_plane{data, frame.width, frame.height, frame.stride_y, 1U};
    const Plane u_plane{uv, frame.width / 2U, frame.height / 2U, frame.stride_uv, 2U};
    const Plane v_plane{uv + 1, frame.width / 2U, frame.height / 2U, frame.stride_uv, 2U};

    // 把车牌的 first_row 开始的 rows 行，缩放到输出图像 left 开始的 columns 列
    const auto draw = [&](int first_row, int rows, std::uint32_t left, std::uint32_t columns) {
        for (std::uint32_t row = 0; row < height_; ++row) {
            const double y = first_row + std::clamp((row + 0.5) * rows / height_ - 0.5, 0.0, rows - 1.0);
            std::uint8_t *out = bgr_.data() + (static_cast<std::size_t>(row) * width_ + left) * 3U;
            for (std::uint32_t column = 0; column < columns; ++column) {
                const double x = std::clamp((column + 0.5) * plate_width / columns - 0.5, 0.0, plate_width - 1.0);
                const Point p = perspective.map(x, y);
                // 每个色度像素对应 2x2 个亮度像素，位置在它们中间
                const Rgb rgb = yuvToRgb(y_plane.sample(p.x, p.y), u_plane.sample(p.x / 2.0F - 0.25F, p.y / 2.0F - 0.25F),
                                         v_plane.sample(p.x / 2.0F - 0.25F, p.y / 2.0F - 0.25F));
                *out++ = rgb.b;
                *out++ = rgb.g;
                *out++ = rgb.r;
            }
        }
    };
    if (double_line) {
        // 上面一行字在前 5/12，下面一行在后 2/3，中间重叠一部分，避免切到字
        draw(0, std::max(1, plate_height * 5 / 12), 0, width_ / 2U);
        draw(plate_height / 3, plate_height - plate_height / 3, width_ / 2U, width_ - width_ / 2U);
    } else {
        draw(0, plate_height, 0, width_);
    }
    return bgr_.data();
}

}  // namespace nodes
