#include "nodes/PreviewNode.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <linux/videodev2.h>

extern "C" {
#include "min_demo/osd_overlay.h"
}

namespace nodes {

PreviewNode::~PreviewNode()
{
    close();
}

bool PreviewNode::open(const PreviewConfig &config, const media::MediaFrame &format)
{
    close();
    config_ = config;
    config_.font_scale = std::max(1U, config.font_scale);
    if (format.format != V4L2_PIX_FMT_NV12) {
        errno = ENOTSUP;
        return false;
    }
    if (preview_image_open(&image_, format.width, format.height, config.width ? config.width : format.width,
                           config.height ? config.height : format.height) != 0) {
        return false;
    }
    if (!server_.start(config.server)) {
        const int error = errno;
        preview_image_close(&image_);
        errno = error;
        return false;
    }

    stats_ = {};
    fps_window_ = {};
    input_fps_ = 0.0;
    preview_fps_ = 0.0;
    next_due_ = Clock::now();
    fps_window_start_ = next_due_;
    std::printf("preview: listening on http://%s:%d/ %ux%u -> %ux%u fps<=%u jpeg=%d\n", config.server.bind.c_str(),
                server_.port(), image_.src_width, image_.src_height, image_.width, image_.height, config.max_fps,
                config.jpeg_quality);
    return true;
}

bool PreviewNode::process(const media::MediaFrame &frame)
{
    const Clock::time_point now = Clock::now();
    const std::uint8_t *jpeg = nullptr;
    std::size_t size = 0;

    ++stats_.input_frames;
    updateFps(now);
    if (!isDue(now) || !server_.hasViewers()) {
        return true;
    }

    const std::uint32_t stride_y = frame.stride_y ? frame.stride_y : frame.width;
    const std::uint32_t stride_uv = frame.stride_uv ? frame.stride_uv : stride_y;
    if (preview_image_load_nv12(&image_, static_cast<const std::uint8_t *>(frame.data), frame.size, stride_y,
                                stride_uv) != 0) {
        return false;
    }
    if (config_.show_fps) {
        drawFps();
    }
    if (preview_image_compress(&image_, config_.jpeg_quality, &jpeg, &size) != 0) {
        return false;
    }
    server_.publish(jpeg, size);
    ++stats_.encoded_frames;
    return true;
}

void PreviewNode::close()
{
    if (!image_.y) {
        return;
    }
    server_.stop();
    preview_image_close(&image_);
    std::printf("preview: closed, input=%llu encoded=%llu sent=%llu\n",
                static_cast<unsigned long long>(stats_.input_frames),
                static_cast<unsigned long long>(stats_.encoded_frames),
                static_cast<unsigned long long>(server_.framesSent()));
}

// 按固定节拍挑选最接近的一帧。如果只比较与上一帧的间隔，
// 30 fps 限到 10 fps 时，每帧早到一点点就会变成隔 4 帧取一帧，实际只有 7.5 fps。
bool PreviewNode::isDue(Clock::time_point now)
{
    if (config_.max_fps == 0U) {
        return true;
    }
    const Clock::duration interval = std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(1)) / config_.max_fps;
    const Clock::duration input_tolerance = std::min<Clock::duration>(interval / 2, std::chrono::milliseconds(10));
    if (now + input_tolerance < next_due_) {
        return false;
    }
    next_due_ = std::max(next_due_ + interval, now);
    return true;
}

void PreviewNode::updateFps(Clock::time_point now)
{
    const std::chrono::duration<double> elapsed = now - fps_window_start_;
    if (elapsed.count() * 1000.0 < static_cast<double>(std::max(100U, config_.fps_interval_ms))) {
        return;
    }
    input_fps_ = static_cast<double>(stats_.input_frames - fps_window_.input_frames) / elapsed.count();
    preview_fps_ = static_cast<double>(stats_.encoded_frames - fps_window_.encoded_frames) / elapsed.count();
    fps_window_ = stats_;
    fps_window_start_ = now;
}

void PreviewNode::drawFps()
{
    constexpr int kLines = 4;
    char text[kLines][40];
    const int scale = static_cast<int>(config_.font_scale);
    const int padding = 3 * scale;
    const int line_height = (OSD_FONT_HEIGHT + 1) * scale;
    const int image_width = static_cast<int>(image_.width);
    const int image_height = static_cast<int>(image_.height);
    std::size_t columns = 0;

    std::snprintf(text[0], sizeof(text[0]), "INPUT FPS: %.1f", input_fps_);
    std::snprintf(text[1], sizeof(text[1]), "MJPEG FPS: %.1f", preview_fps_);
    std::snprintf(text[2], sizeof(text[2]), "SOURCE: %ux%u", image_.src_width, image_.src_height);
    std::snprintf(text[3], sizeof(text[3]), "PREVIEW: %ux%u", image_.width, image_.height);
    for (const char *line : text) {
        columns = std::max(columns, std::strlen(line));
    }

    const int box_width = static_cast<int>(columns) * (OSD_FONT_WIDTH + 1) * scale + 2 * padding;
    const int left = config_.show_fps_on_right ? std::max(0, image_width - box_width - padding) : padding;
    osd_overlay_fill_rect(image_.y, image_width, image_height, static_cast<int>(image_.stride), left, padding, box_width,
                          kLines * line_height + 2 * padding, 32U);
    for (int i = 0; i < kLines; ++i) {
        osd_overlay_draw_text(image_.y, image_width, image_height, static_cast<int>(image_.stride), left + padding,
                              2 * padding + i * line_height, config_.font_scale, text[i], 255U);
    }
}

}  // namespace nodes
