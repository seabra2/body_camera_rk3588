#ifndef RECORD_DEVICE_APP_NODES_PLATE_DECODER_HPP
#define RECORD_DEVICE_APP_NODES_PLATE_DECODER_HPP

#include "nodes/AiDetection.hpp"
#include "nodes/Letterbox.hpp"
#include "nodes/Tensor.hpp"

#include <cstdint>
#include <vector>

namespace nodes {

// 车牌检测和识别模型的输出解码。模型由 tools/plate/ 中的脚本转换，算法与那里的 plate_pipeline.py 一致。

struct PlateBox {
    float score = 0.0F;
    bool double_line = false;
    // 以下都是原画面中的位置，可能稍微超出画面
    float left = 0.0F;
    float top = 0.0F;
    float right = 0.0F;
    float bottom = 0.0F;
    Corners corners;
};

// 是否为车牌检测模型（plate_detect_split）：步长 8、16、32 各有两路输出，分别是框和角点
bool isPlateDetector(const std::vector<Tensor> &outputs, std::uint32_t input_width, std::uint32_t input_height);

// 解出车牌位置，去掉重复的，按得分从高到低排列，最多 8 个。outputs 必须先通过 isPlateDetector 检查。
std::vector<PlateBox> decodePlates(const std::vector<Tensor> &outputs, std::uint32_t input_width, const LetterboxMap &map);

// 是否为车牌识别模型（plate_rec）：一路是各位置上每个字符的得分，一路是颜色的得分
bool isPlateReader(const std::vector<Tensor> &outputs);

// 读出车牌号、概率和颜色。outputs 必须先通过 isPlateReader 检查。
PlateInfo readPlate(const std::vector<Tensor> &outputs);

}  // namespace nodes

#endif
