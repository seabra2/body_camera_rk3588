#ifndef RECORD_DEVICE_APP_NODES_AI_DETECTION_HPP
#define RECORD_DEVICE_APP_NODES_AI_DETECTION_HPP

#include <array>
#include <optional>
#include <string>

namespace nodes {

struct Point {
    float x = 0.0F;
    float y = 0.0F;
};

// 车牌的 4 个角点，按左上、右上、右下、左下排列。车牌倾斜时也是这个顺序。
using Corners = std::array<Point, 4>;

struct PlateInfo {
    std::string text;         // 车牌号，UTF-8；一个字也没认出来时为空
    float confidence = 0.0F;  // 各个字的概率中最低的一个
    const char *color = "";
    bool double_line = false;  // 双层车牌
    Corners corners;           // 在原画面中的位置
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
    std::optional<PlateInfo> plate;  // 使用车牌模型时才有
};

}  // namespace nodes

#endif
