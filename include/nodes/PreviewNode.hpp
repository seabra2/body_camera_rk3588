#ifndef RECORD_DEVICE_APP_NODES_PREVIEW_NODE_HPP
#define RECORD_DEVICE_APP_NODES_PREVIEW_NODE_HPP

#include "media/MediaFrame.hpp"
#include "nodes/MjpegServer.hpp"

#include <chrono>
#include <cstdint>
#include <string>

extern "C" {
#include "min_demo/preview_image.h"
}

namespace nodes {

struct PreviewConfig {
    MjpegServerConfig server;
    std::uint32_t width = 0;  // 0 表示与输入相同
    std::uint32_t height = 0;
    std::uint32_t max_fps = 10;  // 0 表示不限制
    int jpeg_quality = 80;
    bool show_fps = false;  // 在画面角落显示帧率
    bool show_fps_on_right = false;
    std::uint32_t fps_interval_ms = 500;
    std::uint32_t font_scale = 1;
};

// 实时预览：限制帧率、缩小画面、压缩成 JPEG，交给 HTTP 服务。没有人观看时不做编码。
class PreviewNode {
public:
    struct Stats {
        std::uint64_t input_frames = 0;
        std::uint64_t encoded_frames = 0;
    };

    PreviewNode() = default;
    ~PreviewNode();

    PreviewNode(const PreviewNode &) = delete;
    PreviewNode &operator=(const PreviewNode &) = delete;

    // format 说明输入画面的尺寸和格式，只支持 NV12
    bool open(const PreviewConfig &config, const media::MediaFrame &format);
    bool process(const media::MediaFrame &frame);
    void close();

    // 网页上显示的车牌列表。可以在其他线程中调用，没有打开预览时也可以
    void setPlates(const std::string &json) { server_.setPlates(json); }

    int port() const { return server_.port(); }
    const Stats &stats() const { return stats_; }

private:
    using Clock = std::chrono::steady_clock;

    bool isDue(Clock::time_point now);
    void updateFps(Clock::time_point now);
    void drawFps();

    PreviewConfig config_;
    PreviewImage image_{};
    MjpegServer server_;
    Stats stats_;
    Clock::time_point next_due_;
    Clock::time_point fps_window_start_;
    Stats fps_window_;
    double input_fps_ = 0.0;
    double preview_fps_ = 0.0;
};

}  // namespace nodes

#endif
