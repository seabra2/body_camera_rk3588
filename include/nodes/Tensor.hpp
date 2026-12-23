#ifndef RECORD_DEVICE_APP_NODES_TENSOR_HPP
#define RECORD_DEVICE_APP_NODES_TENSOR_HPP

#include <cstddef>
#include <cstdint>

namespace nodes {

// 模型的一路输出，按 通道、行、列 排列；不足 4 维的输出，缺少的维度为 1。
// INT8 输出保留量化值，用到时再换算；其他类型由运行库转换成浮点数。
struct Tensor {
    const std::int8_t *quantized = nullptr;  // 真实值 = (quantized - zero_point) * scale
    const float *real = nullptr;
    bool is_quantized = true;  // 推理之前就能知道用上面哪一个
    std::uint32_t channels = 0;
    std::uint32_t rows = 0;
    std::uint32_t columns = 0;
    std::int32_t zero_point = 0;
    float scale = 1.0F;

    std::size_t size() const { return static_cast<std::size_t>(channels) * rows * columns; }
    bool hasData() const { return is_quantized ? quantized != nullptr : real != nullptr; }
    float at(std::size_t index) const
    {
        return is_quantized ? static_cast<float>(quantized[index] - zero_point) * scale : real[index];
    }
};

}  // namespace nodes

#endif
