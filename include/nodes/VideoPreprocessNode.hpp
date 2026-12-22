#ifndef RECORD_DEVICE_APP_NODES_VIDEO_PREPROCESS_NODE_HPP
#define RECORD_DEVICE_APP_NODES_VIDEO_PREPROCESS_NODE_HPP

#include "media/MediaFrame.hpp"

#include <cstdint>
#include <vector>

extern "C" {
#include "min_demo/nv12_transform.h"
#include "min_demo/osd_overlay.h"
#include "min_demo/rga_processor.h"
}

namespace nodes {

struct PreprocessConfig {
    bool transform_enable = false;
    Nv12Transform transform{};  // 输入尺寸由 open 填写
    OsdOverlayConfig osd{};
};

// 把摄像头画面变成编码器需要的格式：YUYV 转 NV12、裁剪缩放旋转、去掉行填充、加水印。
//
// 裁剪缩放优先用 RGA；RGA 打不开或连续失败时改用 CPU，输出尺寸不变，录像不中断。
class VideoPreprocessNode {
public:
    VideoPreprocessNode() = default;
    ~VideoPreprocessNode() { close(); }

    VideoPreprocessNode(const VideoPreprocessNode &) = delete;
    VideoPreprocessNode &operator=(const VideoPreprocessNode &) = delete;

    bool open(const PreprocessConfig &config, const media::MediaFrame &source_format);
    // 会直接改写 input 指向的画面，以省去一次整帧拷贝。output 在下一次调用前有效。
    bool process(const media::MediaFrame &input, media::MediaFrame &output);
    void close();

    const media::MediaFrame &format() const { return format_; }  // 输出格式：NV12，没有行填充
    const char *scaler() const { return !transform_enabled_ ? "none" : use_rga_ ? "rga" : "cpu"; }

private:
    void transform(std::uint8_t *data, std::uint32_t stride_y, std::uint32_t stride_uv);

    PreprocessConfig config_;
    media::MediaFrame source_;
    media::MediaFrame format_;
    std::vector<std::uint8_t> converted_;    // YUYV 转成的 NV12
    std::vector<std::uint8_t> transformed_;  // 裁剪缩放旋转的结果
    RgaProcessor rga_{};
    bool transform_enabled_ = false;
    bool use_rga_ = false;
    int rga_failures_ = 0;  // 连续失败次数
};

}  // namespace nodes

#endif
