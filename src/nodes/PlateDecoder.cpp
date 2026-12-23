#include "nodes/PlateDecoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>

namespace nodes {

namespace {

constexpr float kMinScore = 0.3F;
constexpr float kMaxOverlap = 0.5F;
constexpr std::size_t kMaxPlates = 8;  // 每个车牌都要再推理一次，限制最坏情况下的耗时

constexpr std::uint32_t kAnchorsPerCell = 3;
constexpr std::uint32_t kBoxValues = 7;      // x、y、宽、高、有没有目标、单层和双层的概率，都已经过 sigmoid
constexpr std::uint32_t kCornerValues = 8;   // 4 个角点的 x、y，以预设框的宽高为单位

// 预设框的宽高，取自模型权重
struct Anchors {
    std::uint32_t stride;  // 一个格子对应模型输入的多少像素
    float size[kAnchorsPerCell][2];
};
constexpr Anchors kAnchors[] = {
    {8U, {{4, 5}, {8, 10}, {13, 16}}},
    {16U, {{23, 29}, {43, 55}, {73, 105}}},
    {32U, {{146, 217}, {231, 300}, {335, 433}}},
};

// 识别模型的字符表，顺序不能改。第 0 个是空白，表示这个位置没有字
constexpr const char *kCharacters[] = {
    "",   "京", "沪", "津", "渝", "冀", "晋", "蒙", "辽", "吉", "黑", "苏", "浙", "皖", "闽", "赣", "鲁", "豫", "鄂", "湘",
    "粤", "桂", "琼", "川", "贵", "云", "藏", "陕", "甘", "青", "宁", "新", "学", "警", "港", "澳", "挂", "使", "领", "民",
    "航", "危", "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "A",  "B",  "C",  "D",  "E",  "F",  "G",  "H",
    "J",  "K",  "L",  "M",  "N",  "P",  "Q",  "R",  "S",  "T",  "U",  "V",  "W",  "X",  "Y",  "Z",  "险", "品",
};
constexpr const char *kColors[] = {"黑色", "蓝色", "绿色", "白色", "黄色"};
constexpr std::uint32_t kCharacterCount = std::size(kCharacters);
static_assert(kCharacterCount == 78U, "识别模型有 78 类字符");

const Tensor *findOutput(const std::vector<Tensor> &outputs, std::uint32_t channels, std::uint32_t columns)
{
    const auto found = std::find_if(outputs.begin(), outputs.end(), [&](const Tensor &output) {
        return output.channels == channels && output.columns == columns;
    });
    return found == outputs.end() ? nullptr : &*found;
}

void collect(const Tensor &boxes, const Tensor &corners, const Anchors &anchors, const LetterboxMap &map,
             std::vector<PlateBox> &found)
{
    const std::size_t cells = static_cast<std::size_t>(boxes.rows) * boxes.columns;
    const auto stride = static_cast<float>(anchors.stride);
    const auto source_x = [&map](float x) { return (x - map.left) * map.scale_x; };
    const auto source_y = [&map](float y) { return (y - map.top) * map.scale_y; };

    for (std::uint32_t a = 0; a < kAnchorsPerCell; ++a) {
        const float anchor_width = anchors.size[a][0];
        const float anchor_height = anchors.size[a][1];
        for (std::size_t cell = 0; cell < cells; ++cell) {
            // 同一个框的各个值相隔 cells 个元素
            const auto box = [&](std::uint32_t i) { return boxes.at((std::size_t{a} * kBoxValues + i) * cells + cell); };
            const auto corner = [&](std::size_t i) { return corners.at((std::size_t{a} * kCornerValues + i) * cells + cell); };

            const float objectness = box(4);
            if (objectness <= kMinScore) {
                continue;  // 绝大多数格子在这里跳过
            }
            PlateBox plate;
            plate.double_line = box(6) > box(5);
            plate.score = objectness * std::max(box(5), box(6));
            if (plate.score <= kMinScore) {
                continue;
            }

            const auto column = static_cast<float>(cell % boxes.columns);
            const auto row = static_cast<float>(cell / boxes.columns);
            const float center_x = (box(0) * 2.0F - 0.5F + column) * stride;
            const float center_y = (box(1) * 2.0F - 0.5F + row) * stride;
            const float half_width = std::pow(box(2) * 2.0F, 2.0F) * anchor_width / 2.0F;
            const float half_height = std::pow(box(3) * 2.0F, 2.0F) * anchor_height / 2.0F;
            plate.left = source_x(center_x - half_width);
            plate.top = source_y(center_y - half_height);
            plate.right = source_x(center_x + half_width);
            plate.bottom = source_y(center_y + half_height);
            for (std::size_t i = 0; i < plate.corners.size(); ++i) {
                plate.corners[i] = {source_x(corner(i * 2U) * anchor_width + column * stride),
                                    source_y(corner(i * 2U + 1U) * anchor_height + row * stride)};
            }
            found.push_back(plate);
        }
    }
}

// 两个框的交集面积除以并集面积
float overlap(const PlateBox &a, const PlateBox &b)
{
    const float width = std::min(a.right, b.right) - std::max(a.left, b.left);
    const float height = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
    if (width <= 0.0F || height <= 0.0F) {
        return 0.0F;
    }
    const float shared = width * height;
    return shared / ((a.right - a.left) * (a.bottom - a.top) + (b.right - b.left) * (b.bottom - b.top) - shared);
}

bool isCharacters(const Tensor &output)
{
    return output.channels > 0U && output.rows == kCharacterCount && output.columns == 1U;
}

bool isColors(const Tensor &output)
{
    return output.channels == std::size(kColors) && output.rows == 1U && output.columns == 1U;
}

}  // namespace

bool isPlateDetector(const std::vector<Tensor> &outputs, std::uint32_t input_width, std::uint32_t input_height)
{
    if (outputs.size() != std::size(kAnchors) * 2U) {
        return false;
    }
    for (const Anchors &anchors : kAnchors) {
        for (const std::uint32_t values : {kBoxValues, kCornerValues}) {
            const Tensor *const output = findOutput(outputs, kAnchorsPerCell * values, input_width / anchors.stride);
            if (!output || output->columns * anchors.stride != input_width || output->rows * anchors.stride != input_height) {
                return false;
            }
        }
    }
    return true;
}

std::vector<PlateBox> decodePlates(const std::vector<Tensor> &outputs, std::uint32_t input_width, const LetterboxMap &map)
{
    std::vector<PlateBox> found;
    for (const Anchors &anchors : kAnchors) {
        const std::uint32_t columns = input_width / anchors.stride;
        const Tensor *const boxes = findOutput(outputs, kAnchorsPerCell * kBoxValues, columns);
        const Tensor *const corners = findOutput(outputs, kAnchorsPerCell * kCornerValues, columns);
        if (boxes && corners && boxes->hasData() && corners->hasData()) {
            collect(*boxes, *corners, anchors, map, found);
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const PlateBox &a, const PlateBox &b) { return a.score > b.score; });

    // 从得分最高的开始保留，去掉和它重叠很多的。同一位置不会既是单层又是双层，所以不区分类别
    std::vector<PlateBox> kept;
    for (const PlateBox &plate : found) {
        const auto repeats = [&plate](const PlateBox &other) { return overlap(plate, other) > kMaxOverlap; };
        if (kept.size() < kMaxPlates && std::none_of(kept.begin(), kept.end(), repeats)) {
            kept.push_back(plate);
        }
    }
    return kept;
}

bool isPlateReader(const std::vector<Tensor> &outputs)
{
    return outputs.size() == 2U && std::count_if(outputs.begin(), outputs.end(), isCharacters) == 1 &&
           std::count_if(outputs.begin(), outputs.end(), isColors) == 1;
}

PlateInfo readPlate(const std::vector<Tensor> &outputs)
{
    PlateInfo plate;
    const auto characters = std::find_if(outputs.begin(), outputs.end(), isCharacters);
    const auto colors = std::find_if(outputs.begin(), outputs.end(), isColors);
    if (characters == outputs.end() || colors == outputs.end() || !characters->hasData() || !colors->hasData()) {
        return plate;
    }

    // 从左到右每个位置取得分最高的字符。同一个字会连续占几个位置，只算一次；
    // 真正重复的字中间有空白隔开
    std::uint32_t previous = 0;
    float lowest = 1.0F;
    for (std::uint32_t position = 0; position < characters->channels; ++position) {
        const auto score = [&](std::uint32_t c) { return characters->at(std::size_t{position} * kCharacterCount + c); };
        std::uint32_t best = 0;
        for (std::uint32_t c = 1; c < kCharacterCount; ++c) {
            if (score(c) > score(best)) {
                best = c;
            }
        }
        if (best != 0U && best != previous) {
            float total = 0.0F;  // 换算成概率
            for (std::uint32_t c = 0; c < kCharacterCount; ++c) {
                total += std::exp(score(c) - score(best));
            }
            lowest = std::min(lowest, 1.0F / total);
            plate.text += kCharacters[best];
        }
        previous = best;
    }
    plate.confidence = plate.text.empty() ? 0.0F : lowest;

    std::size_t color = 0;
    for (std::size_t c = 1; c < std::size(kColors); ++c) {
        if (colors->at(c) > colors->at(color)) {
            color = c;
        }
    }
    plate.color = kColors[color];
    return plate;
}

}  // namespace nodes
