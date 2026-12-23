#include "fake_rknn.hpp"

#include "rknn_api.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>

FakeRknn g_fake_rknn;

namespace {

constexpr std::uint32_t kInputSize = 640;
constexpr std::uint32_t kGrid[3] = {80, 40, 20};
constexpr std::int32_t kZeroPoint = -128;
constexpr float kScale = 1.0F / 255.0F;
constexpr float kCornerScale = 0.02F;  // 角点有正有负，零点为 0
constexpr std::uint32_t kPlateWidth = 168;
constexpr std::uint32_t kPlateHeight = 48;
constexpr std::uint32_t kPositions = 21;
constexpr std::uint32_t kCharacters = 78;
constexpr std::uint32_t kColors = 5;

std::vector<float> g_floats[6];              // 转换成浮点数的输出
std::vector<std::int8_t> g_plate_scores[2];  // 识别模型的字符和颜色得分

bool fails(const char *name, rknn_context context)
{
    return g_fake_rknn.fail == name &&
           (g_fake_rknn.fail_model == FakeRknn::AnyModel || g_fake_rknn.fail_model == static_cast<FakeRknn::Model>(context));
}

std::int8_t quantize(float value, float scale, std::int32_t zero_point)
{
    return static_cast<std::int8_t>(std::lround(value / scale) + zero_point);
}

void describeOutput(rknn_context context, rknn_tensor_attr &attr)
{
    attr.type = RKNN_TENSOR_INT8;
    attr.fmt = RKNN_TENSOR_NCHW;
    attr.n_dims = 4;
    attr.dims[0] = 1;
    attr.zp = kZeroPoint;
    attr.scale = kScale;
    if (context == FakeRknn::Yolo) {
        attr.type = g_fake_rknn.float_output ? RKNN_TENSOR_FLOAT16 : RKNN_TENSOR_INT8;
        attr.dims[1] = g_fake_rknn.output_channels;
        attr.dims[2] = kGrid[attr.index];
        attr.dims[3] = kGrid[attr.index];
        return;
    }
    if (g_fake_rknn.plate_float) {
        attr.type = RKNN_TENSOR_FLOAT16;
    }
    if (context == FakeRknn::PlateDetect) {
        const bool corners = attr.index % 2U == 1U;
        attr.dims[1] = corners ? 24 : 21;
        attr.dims[2] = kGrid[attr.index / 2U];
        attr.dims[3] = kGrid[attr.index / 2U];
        if (corners) {
            attr.zp = 0;
            attr.scale = kCornerScale;
        }
        return;
    }
    attr.fmt = RKNN_TENSOR_UNDEFINED;
    attr.n_dims = attr.index == 0U ? 3 : 2;
    attr.dims[1] = attr.index == 0U ? kPositions : kColors;
    attr.dims[2] = kCharacters;
    attr.scale = 0.1F;
}

std::vector<std::int8_t> &outputData(rknn_context context, std::uint32_t index)
{
    return context == FakeRknn::Yolo ? g_fake_rknn.outputs[index]
           : context == FakeRknn::PlateDetect ? g_fake_rknn.plate_outputs[index] : g_plate_scores[index];
}

}  // namespace

void FakeRknn::reset()
{
    *this = {};
    for (int i = 0; i < 3; ++i) {
        const std::size_t cells = std::size_t{kGrid[i]} * kGrid[i];
        outputs[i].assign(255U * cells, static_cast<std::int8_t>(kZeroPoint));
        plate_outputs[i * 2].assign(21U * cells, static_cast<std::int8_t>(kZeroPoint));
        plate_outputs[i * 2 + 1].assign(24U * cells, 0);
    }
}

void FakeRknn::put(int output, int anchor, int row, int column, float x, float y, float width, float height,
                   float objectness, int class_id, float probability)
{
    const std::size_t grid = kGrid[output];
    const auto set = [&](int channel, float value) {
        outputs[output][(static_cast<std::size_t>(anchor) * 85U + static_cast<std::size_t>(channel)) * grid * grid +
                        static_cast<std::size_t>(row) * grid + static_cast<std::size_t>(column)] =
            quantize(value, kScale, kZeroPoint);
    };
    set(0, x);
    set(1, y);
    set(2, width);
    set(3, height);
    set(4, objectness);
    set(5 + class_id, probability);
}

void FakeRknn::putPlate(int scale, int anchor, int row, int column, float width, float height, float score,
                        bool double_line, const std::vector<float> &corners)
{
    const std::size_t grid = kGrid[scale];
    const std::size_t cell = static_cast<std::size_t>(row) * grid + static_cast<std::size_t>(column);
    const float box[7] = {0.5F, 0.5F, width, height, score, double_line ? 0.0F : 1.0F, double_line ? 1.0F : 0.0F};
    for (std::size_t i = 0; i < 7U; ++i) {
        plate_outputs[scale * 2][(static_cast<std::size_t>(anchor) * 7U + i) * grid * grid + cell] =
            quantize(box[i], kScale, kZeroPoint);
    }
    for (std::size_t i = 0; i < 8U; ++i) {
        plate_outputs[scale * 2 + 1][(static_cast<std::size_t>(anchor) * 8U + i) * grid * grid + cell] =
            quantize(corners[i], kCornerScale, 0);
    }
}

extern "C" {

int rknn_init(rknn_context *context, void *model, uint32_t size, uint32_t, rknn_init_extend *)
{
    if (!model || size == 0U) {
        return RKNN_ERR_MODEL_INVALID;
    }
    const std::string content(static_cast<const char *>(model), size);
    const FakeRknn::Model kind = content == "plate_detect" ? FakeRknn::PlateDetect
                                 : content == "plate_read" ? FakeRknn::PlateRead : FakeRknn::Yolo;
    if (fails("rknn_init", kind)) {
        return RKNN_ERR_MODEL_INVALID;
    }
    *context = kind;
    ++g_fake_rknn.contexts;
    return RKNN_SUCC;
}

int rknn_destroy(rknn_context)
{
    --g_fake_rknn.contexts;
    return RKNN_SUCC;
}

int rknn_query(rknn_context context, rknn_query_cmd command, void *info, uint32_t)
{
    if (command == RKNN_QUERY_SDK_VERSION) {
        auto *version = static_cast<rknn_sdk_version *>(info);
        std::strcpy(version->api_version, "fake");
        std::strcpy(version->drv_version, "fake");
        return RKNN_SUCC;
    }
    if (command == RKNN_QUERY_IN_OUT_NUM) {
        auto *count = static_cast<rknn_input_output_num *>(info);
        count->n_input = static_cast<std::uint32_t>(g_fake_rknn.input_count);
        count->n_output = context == FakeRknn::Yolo ? static_cast<std::uint32_t>(g_fake_rknn.output_count)
                          : context == FakeRknn::PlateDetect ? 6U : 2U;
        return fails("IN_OUT_NUM", context) ? RKNN_ERR_FAIL : RKNN_SUCC;
    }

    auto *attr = static_cast<rknn_tensor_attr *>(info);
    if (command == RKNN_QUERY_INPUT_ATTR) {
        attr->n_dims = 4;
        attr->dims[0] = 1;
        attr->fmt = RKNN_TENSOR_NHWC;
        attr->dims[1] = context == FakeRknn::PlateRead ? kPlateHeight : kInputSize;
        attr->dims[2] = context == FakeRknn::PlateRead ? kPlateWidth : kInputSize;
        attr->dims[3] = g_fake_rknn.input_channels;
        return fails("INPUT_ATTR", context) ? RKNN_ERR_FAIL : RKNN_SUCC;
    }
    describeOutput(context, *attr);
    return fails("OUTPUT_ATTR", context) ? RKNN_ERR_FAIL : RKNN_SUCC;
}

int rknn_inputs_set(rknn_context context, uint32_t count, rknn_input inputs[])
{
    const std::uint32_t size = context == FakeRknn::PlateRead ? kPlateWidth * kPlateHeight * 3U : kInputSize * kInputSize * 3U;
    if (fails("rknn_inputs_set", context) || count != 1U || inputs[0].fmt != RKNN_TENSOR_NHWC ||
        inputs[0].type != RKNN_TENSOR_UINT8 || inputs[0].size != size) {
        return RKNN_ERR_PARAM_INVALID;
    }
    const auto *data = static_cast<const std::uint8_t *>(inputs[0].buf);
    if (context == FakeRknn::PlateRead) {
        g_fake_rknn.plate_images.emplace_back(data, data + size);
    } else {
        g_fake_rknn.input.assign(data, data + size);
    }
    return RKNN_SUCC;
}

int rknn_run(rknn_context context, rknn_run_extend *)
{
    ++g_fake_rknn.runs;
    while (g_fake_rknn.hang) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (context == FakeRknn::PlateRead) {
        const std::size_t run = g_fake_rknn.plate_images.size() - 1U;
        const FakeRknn::Reading reading = run < g_fake_rknn.readings.size() ? g_fake_rknn.readings[run] : FakeRknn::Reading{};
        g_plate_scores[0].assign(std::size_t{kPositions} * kCharacters, static_cast<std::int8_t>(kZeroPoint));
        g_plate_scores[1].assign(kColors, static_cast<std::int8_t>(kZeroPoint));
        for (std::size_t i = 0; i < kPositions; ++i) {
            const int best = i < reading.characters.size() ? reading.characters[i] : 0;
            g_plate_scores[0][i * kCharacters + static_cast<std::size_t>(best)] = 0;  // 得分 12.8
        }
        g_plate_scores[1][static_cast<std::size_t>(reading.color)] = 0;
    }
    return fails("rknn_run", context) ? RKNN_ERR_TIMEOUT : RKNN_SUCC;
}

int rknn_outputs_get(rknn_context context, uint32_t count, rknn_output outputs[], rknn_output_extend *)
{
    // 同一个模型的输出要先还回去，才能再取
    if (fails("rknn_outputs_get", context) || g_fake_rknn.held[context]) {
        return RKNN_ERR_FAIL;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        rknn_tensor_attr attr{};
        attr.index = outputs[i].index;
        describeOutput(context, attr);
        std::vector<std::int8_t> &source = outputData(context, attr.index);
        if (outputs[i].want_float) {
            std::vector<float> &floats = g_floats[attr.index];
            floats.clear();
            for (const std::int8_t value : source) {
                floats.push_back(static_cast<float>(value - attr.zp) * attr.scale);
            }
            outputs[i].buf = floats.data();
            outputs[i].size = static_cast<std::uint32_t>(floats.size() * sizeof(float));
        } else if (attr.type == RKNN_TENSOR_INT8) {
            outputs[i].buf = source.data();
            outputs[i].size = static_cast<std::uint32_t>(source.size());
        } else {
            return RKNN_ERR_PARAM_INVALID;
        }
        outputs[i].size -= g_fake_rknn.short_output ? 1U : 0U;
    }
    g_fake_rknn.held[context] = true;
    ++g_fake_rknn.outputs_held;
    return RKNN_SUCC;
}

int rknn_outputs_release(rknn_context context, uint32_t, rknn_output[])
{
    g_fake_rknn.held[context] = false;
    --g_fake_rknn.outputs_held;
    return RKNN_SUCC;
}

}  // extern "C"
