#ifndef RECORD_DEVICE_APP_NODES_YOLO_DECODER_HPP
#define RECORD_DEVICE_APP_NODES_YOLO_DECODER_HPP

#include "nodes/AiDetection.hpp"
#include "nodes/Letterbox.hpp"
#include "nodes/Tensor.hpp"

#include <cstdint>
#include <vector>

namespace nodes {

// COCO 80 类的名称。编号超出范围时返回 "unknown"。
const char *cocoLabel(int class_id);

// 输出是否符合 YOLOv5 的 80 类模型：三路 INT8 输出，步长分别为 8、16、32
bool isYoloV5(const std::vector<Tensor> &outputs, std::uint32_t input_width, std::uint32_t input_height);

// 从模型输出中解出检测框，去掉重复的框，再换算回原画面的坐标。按得分从高到低排列。
// outputs 必须先通过 isYoloV5 检查。
std::vector<AiDetection> decodeYoloV5(const std::vector<Tensor> &outputs, std::uint32_t input_width,
                                      const LetterboxMap &map);

}  // namespace nodes

#endif
