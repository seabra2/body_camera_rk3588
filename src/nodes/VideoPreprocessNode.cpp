#include "nodes/VideoPreprocessNode.hpp"

#include <cerrno>
#include <cstdio>
#include <ctime>

extern "C" {
#include "min_demo/pixel_convert.h"
}

namespace nodes {

namespace {

constexpr int kMaxRgaFailures = 3;

std::size_t nv12Size(std::uint32_t width, std::uint32_t height)
{
    return static_cast<std::size_t>(width) * height * 3U / 2U;
}

}  // namespace

bool VideoPreprocessNode::open(const PreprocessConfig &config, const media::MediaFrame &source_format)
{
    close();
    if (source_format.format != V4L2_PIX_FMT_NV12 && source_format.format != V4L2_PIX_FMT_YUYV) {
        errno = ENOTSUP;
        return false;
    }

    config_ = config;
    Nv12Transform &transform = config_.transform;
    if (!config.transform_enable) {
        transform = Nv12Transform{};
    }
    transform.input_width = static_cast<std::int32_t>(source_format.width);
    transform.input_height = static_cast<std::int32_t>(source_format.height);
    if (nv12_transform_prepare(&transform) != 0) {
        return false;
    }

    source_ = source_format;
    format_.width = static_cast<std::uint32_t>(transform.output_width);
    format_.height = static_cast<std::uint32_t>(transform.output_height);
    format_.stride_y = format_.width;
    format_.stride_uv = format_.width;
    format_.size = nv12Size(format_.width, format_.height);
    format_.format = V4L2_PIX_FMT_NV12;
    format_.limited_range = source_format.limited_range;

    transform_enabled_ = nv12_transform_is_identity(&transform) == 0;
    if (transform_enabled_) {
        if (source_.format == V4L2_PIX_FMT_YUYV) {
            converted_.resize(nv12Size(source_.width, source_.height));
        }
        use_rga_ = rga_processor_open(&rga_, &transform) == 0;
        if (!use_rga_) {
            std::fprintf(stderr, "preprocess: RGA unavailable, scaling on CPU\n");
        }
    }
    return true;
}

bool VideoPreprocessNode::process(const media::MediaFrame &input, media::MediaFrame &output, std::uint8_t *target)
{
    if (!input.data || format_.size == 0U || input.format != source_.format || input.width != source_.width ||
        input.height != source_.height) {
        errno = EINVAL;
        return false;
    }

    auto *data = static_cast<std::uint8_t *>(input.data);
    std::uint32_t stride_y = input.stride_y;
    std::uint32_t stride_uv = input.stride_uv;
    const std::size_t rows_uv = input.format == V4L2_PIX_FMT_NV12 ? input.height / 2U : 0U;
    if (input.size < static_cast<std::size_t>(stride_y) * input.height + stride_uv * rows_uv) {
        errno = EINVAL;
        return false;
    }

    if (!target && !inPlace()) {
        output_.resize(format_.size);
        target = output_.data();
    }
    if (input.format == V4L2_PIX_FMT_YUYV) {
        std::uint8_t *const converted = transform_enabled_ ? converted_.data() : target;
        if (yuyv_to_nv12(data, stride_y, input.width, input.height, converted) != 0) {
            return false;
        }
        data = converted;
        stride_y = input.width;
        stride_uv = input.width;
    } else if (stride_y < input.width || stride_uv < input.width) {
        errno = EINVAL;
        return false;
    }

    if (transform_enabled_) {
        transform(data, stride_y, stride_uv, target);
        data = target;
    } else if (nv12_pack(data, input.width, input.height, stride_y, stride_uv) != 0) {
        return false;
    }
    osd_overlay_draw(&config_.osd, data, static_cast<int>(format_.width), static_cast<int>(format_.height),
                     static_cast<int>(format_.stride_y), std::time(nullptr));

    output = format_;
    output.data = data;
    output.pts_ms = input.pts_ms;
    output.time_us = input.time_us;
    output.seq = input.seq;
    return true;
}

void VideoPreprocessNode::transform(std::uint8_t *data, std::uint32_t stride_y, std::uint32_t stride_uv, std::uint8_t *target)
{
    if (use_rga_) {
        // RGA 只接受一个行宽，且要对齐；不满足时先去掉行填充
        if (stride_y != stride_uv || stride_y % RGA_STRIDE_ALIGN != 0U) {
            nv12_pack(data, source_.width, source_.height, stride_y, stride_uv);
            stride_y = source_.width;
            stride_uv = source_.width;
        }
        if (rga_processor_run(&rga_, data, stride_y, target) == 0) {
            rga_failures_ = 0;
            return;
        }
        if (++rga_failures_ >= kMaxRgaFailures) {
            std::fprintf(stderr, "preprocess: RGA failed %d times in a row, scaling on CPU from now on\n", rga_failures_);
            use_rga_ = false;
        }
    }
    nv12_transform_run_cpu(&config_.transform, data, stride_y, stride_uv, target);
}

void VideoPreprocessNode::close()
{
    rga_processor_close(&rga_);
    converted_.clear();
    output_.clear();
    source_ = {};
    format_ = {};
    transform_enabled_ = false;
    use_rga_ = false;
    rga_failures_ = 0;
}

}  // namespace nodes
