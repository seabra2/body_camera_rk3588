#ifndef RECORD_DEVICE_APP_NODES_YUV_TO_RGB_HPP
#define RECORD_DEVICE_APP_NODES_YUV_TO_RGB_HPP

#include <algorithm>
#include <cstdint>

namespace nodes {

struct Rgb {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
};

// BT.601 有限范围，系数放大 256 倍
inline Rgb yuvToRgb(int y, int u, int v)
{
    const auto clamp = [](int value) { return static_cast<std::uint8_t>(std::clamp(value >> 8, 0, 255)); };
    const int luma = 298 * (y - 16) + 128;
    u -= 128;
    v -= 128;
    return {clamp(luma + 409 * v), clamp(luma - 100 * u - 208 * v), clamp(luma + 516 * u)};
}

}  // namespace nodes

#endif
