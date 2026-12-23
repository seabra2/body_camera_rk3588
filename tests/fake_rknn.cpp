#include "fake_rknn.hpp"

#include "rknn_api.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

FakeRknn g_fake_rknn;

namespace {

constexpr std::uint32_t kInputSize = 640;
constexpr std::uint32_t kGrid[3] = {80, 40, 20};
constexpr std::int32_t kZeroPoint = -128;
constexpr float kScale = 1.0F / 255.0F;

bool fails(const char *name)
{
    return g_fake_rknn.fail == name;
}

}  // namespace

void FakeRknn::reset()
{
    *this = {};
    for (int i = 0; i < 3; ++i) {
        outputs[i].assign(std::size_t{255} * kGrid[i] * kGrid[i], static_cast<std::int8_t>(kZeroPoint));
    }
}

void FakeRknn::put(int output, int anchor, int row, int column, float x, float y, float width, float height,
                   float objectness, int class_id, float probability)
{
    const std::size_t grid = kGrid[output];
    const auto set = [&](int channel, float value) {
        outputs[output][(static_cast<std::size_t>(anchor) * 85U + static_cast<std::size_t>(channel)) * grid * grid +
                        static_cast<std::size_t>(row) * grid + static_cast<std::size_t>(column)] =
            static_cast<std::int8_t>(std::lround(value / kScale) + kZeroPoint);
    };
    set(0, x);
    set(1, y);
    set(2, width);
    set(3, height);
    set(4, objectness);
    set(5 + class_id, probability);
}

extern "C" {

int rknn_init(rknn_context *context, void *model, uint32_t size, uint32_t, rknn_init_extend *)
{
    if (fails("rknn_init") || !model || size == 0U) {
        return RKNN_ERR_MODEL_INVALID;
    }
    *context = 1;
    ++g_fake_rknn.contexts;
    return RKNN_SUCC;
}

int rknn_destroy(rknn_context)
{
    --g_fake_rknn.contexts;
    return RKNN_SUCC;
}

int rknn_query(rknn_context, rknn_query_cmd command, void *info, uint32_t)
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
        count->n_output = static_cast<std::uint32_t>(g_fake_rknn.output_count);
        return fails("IN_OUT_NUM") ? RKNN_ERR_FAIL : RKNN_SUCC;
    }

    auto *attr = static_cast<rknn_tensor_attr *>(info);
    attr->n_dims = 4;
    attr->dims[0] = 1;
    if (command == RKNN_QUERY_INPUT_ATTR) {
        attr->fmt = RKNN_TENSOR_NHWC;
        attr->dims[1] = kInputSize;
        attr->dims[2] = kInputSize;
        attr->dims[3] = g_fake_rknn.input_channels;
        return fails("INPUT_ATTR") ? RKNN_ERR_FAIL : RKNN_SUCC;
    }
    attr->fmt = RKNN_TENSOR_NCHW;
    attr->type = g_fake_rknn.float_output ? RKNN_TENSOR_FLOAT16 : RKNN_TENSOR_INT8;
    attr->dims[1] = g_fake_rknn.output_channels;
    attr->dims[2] = kGrid[attr->index];
    attr->dims[3] = kGrid[attr->index];
    attr->zp = kZeroPoint;
    attr->scale = kScale;
    return fails("OUTPUT_ATTR") ? RKNN_ERR_FAIL : RKNN_SUCC;
}

int rknn_inputs_set(rknn_context, uint32_t count, rknn_input inputs[])
{
    if (fails("rknn_inputs_set") || count != 1U || inputs[0].fmt != RKNN_TENSOR_NHWC ||
        inputs[0].type != RKNN_TENSOR_UINT8 || inputs[0].size != kInputSize * kInputSize * 3U) {
        return RKNN_ERR_PARAM_INVALID;
    }
    const auto *data = static_cast<const std::uint8_t *>(inputs[0].buf);
    g_fake_rknn.input.assign(data, data + inputs[0].size);
    return RKNN_SUCC;
}

int rknn_run(rknn_context, rknn_run_extend *)
{
    ++g_fake_rknn.runs;
    while (g_fake_rknn.hang) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return fails("rknn_run") ? RKNN_ERR_TIMEOUT : RKNN_SUCC;
}

int rknn_outputs_get(rknn_context, uint32_t count, rknn_output outputs[], rknn_output_extend *)
{
    if (fails("rknn_outputs_get") || g_fake_rknn.outputs_held != 0) {
        return RKNN_ERR_FAIL;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::int8_t> &source = g_fake_rknn.outputs[outputs[i].index];
        outputs[i].buf = source.data();
        outputs[i].size = static_cast<std::uint32_t>(source.size()) - (g_fake_rknn.short_output ? 1U : 0U);
    }
    ++g_fake_rknn.outputs_held;
    return RKNN_SUCC;
}

int rknn_outputs_release(rknn_context, uint32_t, rknn_output[])
{
    --g_fake_rknn.outputs_held;
    return RKNN_SUCC;
}

}  // extern "C"
