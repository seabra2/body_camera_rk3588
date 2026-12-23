#ifndef RECORD_DEVICE_APP_NODES_VIDEO_ENCODER_NODE_HPP
#define RECORD_DEVICE_APP_NODES_VIDEO_ENCODER_NODE_HPP

#include "media/MediaFrame.hpp"
#include "media/MediaPacket.hpp"
#include "nodes/FramePool.hpp"

#include <cstdint>
#include <functional>
#include <memory>

extern "C" {
#include "min_demo/demo_pipeline.h"
#include "min_demo/mpp_encoder.h"
}

namespace nodes {

class VideoEncoderNode {
public:
    using PacketCallback = std::function<bool(const media::EncodedVideoPacket &)>;

    struct Stats {
        std::uint64_t frames = 0;
        std::uint64_t direct_frames = 0;  // 没有复制、直接编码的帧数
        double callback_max_ms = 0.0;
        std::uint64_t callback_over_20ms = 0;
        std::uint64_t callback_over_100ms = 0;
        std::uint64_t callback_over_500ms = 0;
    };

    VideoEncoderNode();
    ~VideoEncoderNode();

    VideoEncoderNode(const VideoEncoderNode &) = delete;
    VideoEncoderNode &operator=(const VideoEncoderNode &) = delete;

    bool open(const DemoPipelineConfig &config, const media::MediaFrame &input_format);
    // 编码器能直接读取的画面内存，打开之后调用。不支持时返回空，画面用普通内存，编码前会多复制一次
    std::shared_ptr<FrameMemory> frameMemory() const;
    bool writeHeaders(const PacketCallback &callback);
    bool encode(const media::MediaFrame &frame, bool eos, const PacketCallback &callback);
    const Stats &stats() const { return stats_; }
    void close();

private:
    static int packetThunk(void *opaque, const void *data, std::size_t size, int eos);
    bool emitPacket(const void *data, std::size_t size);

    MppEncoder encoder_{};
    Stats stats_;
    media::VideoCodec codec_ = media::VideoCodec::H264;
    const PacketCallback *active_callback_ = nullptr;
    std::uint64_t next_packet_seq_ = 0;
    std::int64_t active_pts_ms_ = 0;
    std::int64_t active_time_us_ = 0;
    bool emitting_header_ = false;
    bool opened_ = false;
};

}  // namespace nodes

#endif
