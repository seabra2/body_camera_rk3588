#ifndef RECORD_DEVICE_APP_NODES_VIDEO_SOURCE_NODE_HPP
#define RECORD_DEVICE_APP_NODES_VIDEO_SOURCE_NODE_HPP

#include "media/MediaFrame.hpp"

#include <cstdint>
#include <vector>

extern "C" {
#include "min_demo/demo_pipeline.h"
#include "min_demo/v4l2_capture.h"
}

namespace nodes {

// 摄像头采集节点。USB 摄像头的 MJPEG 在这里解码成 NV12，下游不用区分。
class VideoSourceNode {
public:
    VideoSourceNode();
    ~VideoSourceNode();

    VideoSourceNode(const VideoSourceNode &) = delete;
    VideoSourceNode &operator=(const VideoSourceNode &) = delete;

    bool open(const DemoPipelineConfig &config);
    // 画面写到 target，长度至少是 format().size。target 为空时写到节点自己的内存，下一次 read() 或 close() 之前有效
    bool read(media::MediaFrame &frame, std::uint8_t *target = nullptr);
    void close();

    const V4L2Capture &capture() const { return capture_; }
    const media::MediaFrame &format() const { return format_; }  // read() 给出的画面格式

private:
    bool copyFrame(const V4L2CaptureFrame &captured, std::uint8_t *target);

    V4L2Capture capture_{};
    media::MediaFrame format_;
    std::vector<std::uint8_t> buffer_;
    std::uint64_t next_seq_ = 0;
    std::uint64_t first_timestamp_ns_ = 0;
    std::int64_t last_pts_ms_ = 0;
    std::int64_t last_time_us_ = 0;
    int timeout_ms_ = 2000;
};

}  // namespace nodes

#endif
