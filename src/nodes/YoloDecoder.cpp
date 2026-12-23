#include "nodes/YoloDecoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>

namespace nodes {

namespace {

constexpr float kMinScore = 0.25F;
constexpr float kMaxOverlap = 0.45F;
constexpr std::size_t kMaxDetections = 64;

constexpr const char *kLabels[] = {
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat", "traffic light",
    "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep", "cow",
    "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee",
    "skis", "snowboard", "sports ball", "kite", "baseball bat", "baseball glove", "skateboard", "surfboard",
    "tennis racket", "bottle", "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple",
    "sandwich", "orange", "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch",
    "potted plant", "bed", "dining table", "toilet", "tv", "laptop", "mouse", "remote", "keyboard", "cell phone",
    "microwave", "oven", "toaster", "sink", "refrigerator", "book", "clock", "vase", "scissors", "teddy bear",
    "hair drier", "toothbrush",
};
constexpr std::uint32_t kClasses = sizeof(kLabels) / sizeof(kLabels[0]);
static_assert(kClasses == 80U, "COCO 有 80 类");

// 每个格子预测 3 个框，每个框依次为：x、y、宽、高、有没有目标、80 类的概率
constexpr std::uint32_t kAnchorsPerCell = 3;
constexpr std::uint32_t kValuesPerBox = 5U + kClasses;

// 预设框的宽高，和训练时一致
struct Anchors {
    std::uint32_t stride;  // 一个格子对应模型输入的多少像素
    float size[kAnchorsPerCell][2];
};
constexpr Anchors kAnchors[] = {
    {8U, {{10, 13}, {16, 30}, {33, 23}}},
    {16U, {{30, 61}, {62, 45}, {59, 119}}},
    {32U, {{116, 90}, {156, 198}, {373, 326}}},
};

// 模型输入坐标中的一个框
struct Candidate {
    int class_id;
    float score;
    float left;
    float top;
    float right;
    float bottom;
};

const Anchors *findAnchors(const Tensor &output, std::uint32_t input_width)
{
    for (const Anchors &anchors : kAnchors) {
        if (output.columns * anchors.stride == input_width) {
            return &anchors;
        }
    }
    return nullptr;
}

void collect(const Tensor &output, const Anchors &anchors, std::vector<Candidate> &candidates)
{
    const std::size_t cells = static_cast<std::size_t>(output.rows) * output.columns;
    const auto real = [&output](std::int8_t value) {
        return static_cast<float>(value - output.zero_point) * output.scale;
    };

    for (std::uint32_t a = 0; a < kAnchorsPerCell; ++a) {
        for (std::size_t cell = 0; cell < cells; ++cell) {
            // 同一个框的各个值相隔 cells 个元素
            const std::int8_t *const box = output.quantized + static_cast<std::size_t>(a) * kValuesPerBox * cells + cell;
            const float objectness = real(box[4U * cells]);
            if (objectness < kMinScore) {
                continue;  // 绝大多数格子在这里跳过
            }

            std::uint32_t best = 0;
            for (std::uint32_t c = 1; c < kClasses; ++c) {
                if (box[(5U + c) * cells] > box[(5U + best) * cells]) {
                    best = c;
                }
            }
            const float score = objectness * real(box[(5U + best) * cells]);
            if (score < kMinScore) {
                continue;
            }

            const auto column = static_cast<float>(cell % output.columns);
            const auto row = static_cast<float>(cell / output.columns);
            const auto stride = static_cast<float>(anchors.stride);
            const float center_x = (real(box[0]) * 2.0F - 0.5F + column) * stride;
            const float center_y = (real(box[cells]) * 2.0F - 0.5F + row) * stride;
            const float half_width = std::pow(real(box[2U * cells]) * 2.0F, 2.0F) * anchors.size[a][0] / 2.0F;
            const float half_height = std::pow(real(box[3U * cells]) * 2.0F, 2.0F) * anchors.size[a][1] / 2.0F;
            candidates.push_back({static_cast<int>(best), score, center_x - half_width, center_y - half_height,
                                  center_x + half_width, center_y + half_height});
        }
    }
}

// 两个框的交集面积除以并集面积
float overlap(const Candidate &a, const Candidate &b)
{
    const float width = std::min(a.right, b.right) - std::max(a.left, b.left);
    const float height = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
    if (width <= 0.0F || height <= 0.0F) {
        return 0.0F;
    }
    const float shared = width * height;
    return shared / ((a.right - a.left) * (a.bottom - a.top) + (b.right - b.left) * (b.bottom - b.top) - shared);
}

int toSource(float value, float offset, float scale, std::uint32_t limit)
{
    return static_cast<int>(std::lround(std::clamp((value - offset) * scale, 0.0F, static_cast<float>(limit))));
}

}  // namespace

const char *cocoLabel(int class_id)
{
    return class_id >= 0 && class_id < static_cast<int>(kClasses) ? kLabels[class_id] : "unknown";
}

bool isYoloV5(const std::vector<Tensor> &outputs, std::uint32_t input_width, std::uint32_t input_height)
{
    if (outputs.size() != std::size(kAnchors)) {
        return false;
    }
    for (const Anchors &anchors : kAnchors) {
        const auto matches = [&](const Tensor &output) {
            return output.is_quantized && output.channels == kAnchorsPerCell * kValuesPerBox && output.columns * anchors.stride == input_width &&
                   output.rows * anchors.stride == input_height;
        };
        if (std::none_of(outputs.begin(), outputs.end(), matches)) {
            return false;
        }
    }
    return true;
}

std::vector<AiDetection> decodeYoloV5(const std::vector<Tensor> &outputs, std::uint32_t input_width,
                                      const LetterboxMap &map)
{
    std::vector<Candidate> candidates;
    for (const Tensor &output : outputs) {
        const Anchors *const anchors = findAnchors(output, input_width);
        if (output.quantized && anchors) {
            collect(output, *anchors, candidates);
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate &a, const Candidate &b) { return a.score > b.score; });

    // 非极大值抑制：从得分最高的开始保留，去掉和它同类且重叠很多的框
    std::vector<Candidate> kept;
    std::vector<AiDetection> detections;
    for (const Candidate &candidate : candidates) {
        if (detections.size() >= kMaxDetections) {
            break;
        }
        const auto repeats = [&candidate](const Candidate &other) {
            return other.class_id == candidate.class_id && overlap(other, candidate) > kMaxOverlap;
        };
        if (std::any_of(kept.begin(), kept.end(), repeats)) {
            continue;
        }
        kept.push_back(candidate);

        AiDetection item;
        item.class_id = candidate.class_id;
        item.label = cocoLabel(candidate.class_id);
        item.score = candidate.score;
        item.x = toSource(candidate.left, map.left, map.scale_x, map.source_width);
        item.y = toSource(candidate.top, map.top, map.scale_y, map.source_height);
        item.width = toSource(candidate.right, map.left, map.scale_x, map.source_width) - item.x;
        item.height = toSource(candidate.bottom, map.top, map.scale_y, map.source_height) - item.y;
        if (item.width > 0 && item.height > 0) {  // 完全落在灰边里的框没有意义
            detections.push_back(item);
        }
    }
    return detections;
}

}  // namespace nodes
