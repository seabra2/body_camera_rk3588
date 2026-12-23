#include "nodes/VideoEncoderNode.hpp"

#include "media/AnnexB.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>

namespace nodes {

VideoEncoderNode::VideoEncoderNode() = default;

VideoEncoderNode::~VideoEncoderNode()
{
    close();
}

bool VideoEncoderNode::open(const DemoPipelineConfig &config, const media::MediaFrame &input_format)
{
    MppEncoderConfig encoder_config{};

    close();

    encoder_config.codec = config.codec;
    encoder_config.width = input_format.width;
    encoder_config.height = input_format.height;
    encoder_config.fps = config.fps;
    encoder_config.gop = config.gop;
    encoder_config.bitrate = config.bitrate;
    encoder_config.pixfmt = input_format.format;

    if (mpp_encoder_open(&encoder_, &encoder_config) != 0) {
        return false;
    }

    codec_ = (config.codec == MPP_ENCODER_CODEC_H265) ? media::VideoCodec::H265 : media::VideoCodec::H264;
    next_packet_seq_ = 0;
    stats_ = Stats{};
    opened_ = true;
    return true;
}

bool VideoEncoderNode::writeHeaders(const PacketCallback &callback)
{
    if (!opened_) {
        errno = EINVAL;
        return false;
    }

    active_callback_ = &callback;
    active_pts_ms_ = 0;
    active_time_us_ = 0;
    emitting_header_ = true;
    const int rc = mpp_encoder_write_headers(&encoder_, &VideoEncoderNode::packetThunk, this);
    emitting_header_ = false;
    active_callback_ = nullptr;
    return rc == 0;
}

bool VideoEncoderNode::encode(const media::MediaFrame &frame, bool eos, const PacketCallback &callback)
{
    if (!opened_ || !frame.data) {
        errno = EINVAL;
        return false;
    }

    active_callback_ = &callback;
    active_pts_ms_ = frame.pts_ms;
    active_time_us_ = frame.time_us;
    emitting_header_ = false;
    const int rc = mpp_encoder_encode_frame(&encoder_,
                                            frame.data,
                                            frame.size,
                                            eos ? 1 : 0,
                                            frame.pts_ms,
                                            &VideoEncoderNode::packetThunk,
                                            this);
    active_callback_ = nullptr;
    if (rc != 0) {
        return false;
    }
    ++stats_.frames;
    return true;
}

void VideoEncoderNode::close()
{
    if (opened_) {
        mpp_encoder_close(&encoder_);
    }
    active_callback_ = nullptr;
    next_packet_seq_ = 0;
    active_pts_ms_ = 0;
    active_time_us_ = 0;
    emitting_header_ = false;
    opened_ = false;
}

int VideoEncoderNode::packetThunk(void *opaque, const void *data, std::size_t size, int)
{
    auto *node = static_cast<VideoEncoderNode *>(opaque);
    if (!node) {
        errno = EINVAL;
        return -1;
    }
    return node->emitPacket(data, size) ? 0 : -1;
}

bool VideoEncoderNode::emitPacket(const void *data, std::size_t size)
{
    if (!active_callback_) {
        errno = EINVAL;
        return false;
    }

    media::EncodedVideoPacket packet;
    packet.data = data;
    packet.size = size;
    packet.codec = codec_;
    packet.pts_ms = active_pts_ms_;
    packet.time_us = active_time_us_;
    packet.seq = next_packet_seq_++;
    packet.keyframe = !emitting_header_ && media::isKeyframe(data, size, codec_);

    // 回调里只应该入队；这里的耗时变长，说明输出跟不上，正在拖慢编码
    const auto start = std::chrono::steady_clock::now();
    const bool ok = (*active_callback_)(packet);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    stats_.callback_max_ms = std::max(stats_.callback_max_ms, ms);
    stats_.callback_over_20ms += ms > 20.0 ? 1U : 0U;
    stats_.callback_over_100ms += ms > 100.0 ? 1U : 0U;
    stats_.callback_over_500ms += ms > 500.0 ? 1U : 0U;
    return ok;
}

}  // namespace nodes
