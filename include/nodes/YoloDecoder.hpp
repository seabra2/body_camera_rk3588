#ifndef RECORD_DEVICE_APP_NODES_YOLO_DECODER_HPP
#define RECORD_DEVICE_APP_NODES_YOLO_DECODER_HPP

#include "nodes/Letterbox.hpp"

#include <cstdint>
#include <vector>

namespace nodes {

// 模型的一路量化输出，按 通道、行、列 排列。真实值 = (data - zero_point) * scale
struct QuantTensor {
    const std::int8_t *data = nullptr;
    std::uint32_t channels = 0;
    std::uint32_t rows = 0;
    std::uint32_t columns = 0;
    std::int32_t zero_point = 0;
    float scale = 1.0F;
};

struct AiDetection {
    int class_id = -1;
    const char *label = "";
    float score = 0.0F;
    // 在原画面中的位置，单位为像素
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// COCO 80 类的名称。编号超出范围时返回 "unknown"。
const char *cocoLabel(int class_id);

// 输出是否符合 YOLOv5 的 80 类模型：三路输出，步长分别为 8、16、32
bool isYoloV5(const std::vector<QuantTensor> &outputs, std::uint32_t input_width, std::uint32_t input_height);

// 从模型输出中解出检测框，去掉重复的框，再换算回原画面的坐标。按得分从高到低排列。
// outputs 必须先通过 isYoloV5 检查。
std::vector<AiDetection> decodeYoloV5(const std::vector<QuantTensor> &outputs, std::uint32_t input_width,
                                      const LetterboxMap &map);

}  // namespace nodes

#endif
