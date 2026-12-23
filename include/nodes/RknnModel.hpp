#ifndef RECORD_DEVICE_APP_NODES_RKNN_MODEL_HPP
#define RECORD_DEVICE_APP_NODES_RKNN_MODEL_HPP

#include "nodes/Tensor.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nodes {

// 对瑞芯微 RKNN 运行库的简单封装：加载模型、在 NPU 上运行、取回输出。
// 只支持一路 3 通道图像输入的模型。编译时没有启用 USE_RKNN_DETECTOR 则 open 总是失败。
class RknnModel {
public:
    RknnModel();
    ~RknnModel();

    RknnModel(const RknnModel &) = delete;
    RknnModel &operator=(const RknnModel &) = delete;

    bool open(const std::string &path);
    // image 为 inputWidth() * inputHeight() * 3 字节，通道顺序（RGB 或 BGR）由模型决定。
    // 成功后 outputs() 中的数据在下次 run 或 close 之前有效。
    bool run(const std::uint8_t *image);
    void close();

    std::uint32_t inputWidth() const { return input_width_; }
    std::uint32_t inputHeight() const { return input_height_; }
    const std::vector<Tensor> &outputs() const { return outputs_; }
    const std::string &error() const { return error_; }  // 最近一次失败的原因

private:
    struct Runtime;

    bool load(const std::string &path);
    void releaseOutputs();
    bool fail(const std::string &reason);

    std::unique_ptr<Runtime> runtime_;
    std::uint32_t input_width_ = 0;
    std::uint32_t input_height_ = 0;
    std::vector<Tensor> outputs_;
    std::string error_;
};

}  // namespace nodes

#endif
