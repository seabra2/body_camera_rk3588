#include "nodes/VideoSourceNode.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

extern "C" {
#include "min_demo/mjpeg_decoder.h"
}

namespace nodes {

namespace {

constexpr int kMaxDamagedFrames = 30;  // 连续这么多帧解不出来，说明不是偶发的传输错误

}  // namespace

VideoSourceNode::VideoSourceNode()
{
    capture_.fd = -1;
}

VideoSourceNode::~VideoSourceNode()
{
    close();
}

bool VideoSourceNode::open(const DemoPipelineConfig &config)
{
    close();

    timeout_ms_ = config.capture_timeout_ms;

    if (v4l2_capture_open(&capture_,
                          config.capture_device,
                          config.width,
                          config.height,
                          config.pixfmt,
                          config.fps) != 0) {
        return false;
    }

    format_ = {};
    format_.width = capture_.width;
    format_.height = capture_.height;
    if (capture_.pixfmt == V4L2_PIX_FMT_MJPEG) {
        format_.format = V4L2_PIX_FMT_NV12;
        format_.limited_range = true;  // 解码时已经换算成 16～235
        format_.stride_y = capture_.width;
        format_.stride_uv = capture_.width;
        format_.size = v4l2_capture_frame_size(capture_.width, capture_.height, V4L2_PIX_FMT_NV12);
    } else {
        format_.format = capture_.pixfmt;
        format_.stride_y = capture_.stride_y;
        format_.stride_uv = capture_.stride_uv;
        format_.size = capture_.frame_size;
    }
    return true;
}

// 拷贝一次并立即归还：下游会多次读这一帧，而驱动缓冲可能不带 CPU 缓存，反复读更慢；
// 同时避免下游变慢时长期占住驱动缓冲而丢帧。能否去掉这次拷贝，需要在板子上实测再定。
// MJPEG 在这里直接解码到 target，不多拷贝一次。
bool VideoSourceNode::copyFrame(const V4L2CaptureFrame &captured, std::uint8_t *target)
{
    if (capture_.pixfmt == V4L2_PIX_FMT_MJPEG) {
        return mjpeg_decode_nv12(static_cast<const std::uint8_t *>(captured.data), captured.size, capture_.width,
                                 capture_.height, target) == 0;
    }
    std::memcpy(target, captured.data, captured.size);
    return true;
}

bool VideoSourceNode::read(media::MediaFrame &frame, std::uint8_t *target)
{
    V4L2CaptureFrame captured{};

    if (capture_.fd < 0) {
        errno = EINVAL;
        return false;
    }
    if (!target) {
        buffer_.resize(format_.size);
        target = buffer_.data();
    }
    for (int damaged = 0;;) {
        if (v4l2_capture_dequeue(&capture_, &captured, timeout_ms_) != 0) {
            return false;
        }
        const bool copied = copyFrame(captured, target);
        const int error = errno;
        if (v4l2_capture_requeue(&capture_, &captured) != 0) {
            return false;
        }
        if (copied) {
            break;
        }
        // USB 传输偶尔出错，跳过损坏的帧；其他错误重试也没有用
        --capture_.stats.frames;
        ++capture_.stats.corrupt;
        if (error != EIO || ++damaged >= kMaxDamagedFrames) {
            std::fprintf(stderr, "v4l2_capture: cannot decode MJPEG: %s\n", std::strerror(error));
            errno = error;
            return false;
        }
    }

    // 时间戳取自驱动，不受上层调度和排队影响；第一帧为 0，保证严格递增
    const auto time_us = static_cast<std::int64_t>(captured.timestamp_ns / 1000U);
    if (next_seq_ == 0U) {
        first_timestamp_ns_ = captured.timestamp_ns;
        last_pts_ms_ = 0;
        last_time_us_ = time_us;
    } else {
        const auto elapsed_ns = static_cast<std::int64_t>(captured.timestamp_ns - first_timestamp_ns_);
        last_pts_ms_ = std::max(elapsed_ns / 1000000, last_pts_ms_ + 1);
        last_time_us_ = std::max(time_us, last_time_us_ + 1000);
    }

    frame = format_;
    frame.data = target;
    frame.seq = next_seq_;
    frame.pts_ms = last_pts_ms_;
    frame.time_us = last_time_us_;
    ++next_seq_;
    return true;
}

void VideoSourceNode::close()
{
    v4l2_capture_close(&capture_);
    buffer_.clear();
    next_seq_ = 0;
}

}  // namespace nodes
