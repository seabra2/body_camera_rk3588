#include "nodes/RknnModel.hpp"

#include <cerrno>
#include <cstdio>
#include <fstream>
#include <iterator>

#ifdef HAVE_RKNN_DETECTOR
#include "rknn_api.h"
#endif

namespace nodes {

#ifdef HAVE_RKNN_DETECTOR
struct RknnModel::Runtime {
    std::vector<char> file;  // 模型文件内容，运行期间一直保留
    rknn_context context = 0;
    bool opened = false;
    std::vector<rknn_output> outputs;
    bool outputs_held = false;  // 输出内存归运行库所有，用完要还回去
};
#else
struct RknnModel::Runtime {
};
#endif

RknnModel::RknnModel() = default;

RknnModel::~RknnModel()
{
    close();
}

bool RknnModel::fail(const std::string &reason)
{
    error_ = reason;
    errno = EIO;
    return false;
}

bool RknnModel::open(const std::string &path)
{
    close();
    runtime_ = std::make_unique<Runtime>();
    if (!load(path)) {
        close();
        return false;
    }
    return true;
}

#ifndef HAVE_RKNN_DETECTOR

bool RknnModel::load(const std::string &)
{
    return fail("this build has no AI support, rebuild with USE_RKNN_DETECTOR=1 bash scripts/build.sh");
}

bool RknnModel::run(const std::uint8_t *)
{
    return fail("model is not open");
}

void RknnModel::releaseOutputs() {}

void RknnModel::close()
{
    runtime_.reset();
}

#else

namespace {

std::string failure(const char *function, int code)
{
    return std::string(function) + " failed, ret=" + std::to_string(code);
}

}  // namespace

bool RknnModel::load(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    runtime_->file.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    if (runtime_->file.empty()) {
        return fail("cannot read model " + path);
    }

    int ret = rknn_init(&runtime_->context, runtime_->file.data(), static_cast<std::uint32_t>(runtime_->file.size()), 0,
                        nullptr);
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_init", ret));
    }
    runtime_->opened = true;

    rknn_input_output_num count{};
    ret = rknn_query(runtime_->context, RKNN_QUERY_IN_OUT_NUM, &count, sizeof(count));
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_query(IN_OUT_NUM)", ret));
    }
    if (count.n_input != 1U || count.n_output == 0U) {
        return fail("model must have exactly one input");
    }

    rknn_tensor_attr attr{};
    ret = rknn_query(runtime_->context, RKNN_QUERY_INPUT_ATTR, &attr, sizeof(attr));
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_query(INPUT_ATTR)", ret));
    }
    const bool nchw = attr.fmt == RKNN_TENSOR_NCHW;
    if (attr.n_dims != 4U || attr.dims[nchw ? 1 : 3] != 3U) {
        return fail("model input must be a 3-channel image");
    }
    input_height_ = attr.dims[nchw ? 2 : 1];
    input_width_ = attr.dims[nchw ? 3 : 2];

    for (std::uint32_t i = 0; i < count.n_output; ++i) {
        attr = {};
        attr.index = i;
        ret = rknn_query(runtime_->context, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof(attr));
        if (ret != RKNN_SUCC) {
            return fail(failure("rknn_query(OUTPUT_ATTR)", ret));
        }
        if (attr.n_dims < 2U || attr.n_dims > 4U || attr.dims[0] != 1U || (attr.n_dims == 4U && attr.fmt != RKNN_TENSOR_NCHW)) {
            return fail("unsupported model output layout");
        }
        Tensor output;
        output.is_quantized = attr.type == RKNN_TENSOR_INT8;
        output.channels = attr.dims[1];
        output.rows = attr.n_dims > 2U ? attr.dims[2] : 1U;
        output.columns = attr.n_dims > 3U ? attr.dims[3] : 1U;
        output.zero_point = attr.zp;
        output.scale = attr.scale;
        outputs_.push_back(output);
    }

    rknn_sdk_version version{};
    if (rknn_query(runtime_->context, RKNN_QUERY_SDK_VERSION, &version, sizeof(version)) == RKNN_SUCC) {
        std::printf("rknn: runtime=%s driver=%s\n", version.api_version, version.drv_version);
    }
    return true;
}

bool RknnModel::run(const std::uint8_t *image)
{
    if (!runtime_) {
        return fail("model is not open");
    }
    releaseOutputs();

    rknn_input input{};
    input.buf = const_cast<std::uint8_t *>(image);  // 运行库只读取，接口没有写 const
    input.size = input_width_ * input_height_ * 3U;
    input.type = RKNN_TENSOR_UINT8;
    input.fmt = RKNN_TENSOR_NHWC;
    int ret = rknn_inputs_set(runtime_->context, 1, &input);
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_inputs_set", ret));
    }
    ret = rknn_run(runtime_->context, nullptr);
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_run", ret));
    }

    // INT8 输出直接取量化值，省去运行库对全部输出做一次转换；其他类型（例如 FP16）转换成 float
    runtime_->outputs.assign(outputs_.size(), rknn_output{});
    for (std::size_t i = 0; i < outputs_.size(); ++i) {
        runtime_->outputs[i].index = static_cast<std::uint32_t>(i);
        runtime_->outputs[i].want_float = outputs_[i].is_quantized ? 0 : 1;
    }
    ret = rknn_outputs_get(runtime_->context, static_cast<std::uint32_t>(outputs_.size()), runtime_->outputs.data(),
                           nullptr);
    if (ret != RKNN_SUCC) {
        return fail(failure("rknn_outputs_get", ret));
    }
    runtime_->outputs_held = true;

    for (std::size_t i = 0; i < outputs_.size(); ++i) {
        const rknn_output &output = runtime_->outputs[i];
        const std::size_t required = outputs_[i].size() * (outputs_[i].is_quantized ? sizeof(std::int8_t) : sizeof(float));
        if (!output.buf || output.size < required) {
            releaseOutputs();
            return fail("model returned a short output");
        }
        if (outputs_[i].is_quantized) {
            outputs_[i].quantized = static_cast<const std::int8_t *>(output.buf);
        } else {
            outputs_[i].real = static_cast<const float *>(output.buf);
        }
    }
    return true;
}

void RknnModel::releaseOutputs()
{
    for (Tensor &output : outputs_) {
        output.quantized = nullptr;
        output.real = nullptr;
    }
    if (runtime_->outputs_held) {
        rknn_outputs_release(runtime_->context, static_cast<std::uint32_t>(runtime_->outputs.size()),
                             runtime_->outputs.data());
        runtime_->outputs_held = false;
    }
}

void RknnModel::close()
{
    if (runtime_) {
        releaseOutputs();
        if (runtime_->opened) {
            rknn_destroy(runtime_->context);
        }
        runtime_.reset();
    }
    input_width_ = 0;
    input_height_ = 0;
    outputs_.clear();
}

#endif

}  // namespace nodes
