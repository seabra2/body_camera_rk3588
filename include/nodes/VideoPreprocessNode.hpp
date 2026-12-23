#ifndef RECORD_DEVICE_APP_NODES_VIDEO_PREPROCESS_NODE_HPP
#define RECORD_DEVICE_APP_NODES_VIDEO_PREPROCESS_NODE_HPP

#include "media/MediaFrame.hpp"

#include <cstdint>
#include <linux/videodev2.h>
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
    // 不用转换格式，也不用裁剪缩放：直接在 input 上去掉行填充、加水印，不产生新的画面
    bool inPlace() const { return !transform_enabled_ && source_.format == V4L2_PIX_FMT_NV12; }
    // inPlace() 时 output 指向 input 的内存。否则写到 target，长度至少是 format().size；
    // target 为空时写到节点自己的内存，下一次调用前有效。任何情况下 input 的内容都可能被改写。
    bool process(const media::MediaFrame &input, media::MediaFrame &output, std::uint8_t *target = nullptr);
    void close();

    const media::MediaFrame &format() const { return format_; }  // 输出格式：NV12，没有行填充
    const char *scaler() const { return !transform_enabled_ ? "none" : use_rga_ ? "rga" : "cpu"; }

private:
    void transform(std::uint8_t *data, std::uint32_t stride_y, std::uint32_t stride_uv, std::uint8_t *target);

    PreprocessConfig config_;
    media::MediaFrame source_;
    media::MediaFrame format_;
    std::vector<std::uint8_t> converted_;  // YUYV 转成的 NV12，之后还要缩放时使用
    std::vector<std::uint8_t> output_;     // 调用方没有给 target 时使用
    RgaProcessor rga_{};
    bool transform_enabled_ = false;
    bool use_rga_ = false;
    int rga_failures_ = 0;  // 连续失败次数
};

}  // namespace nodes

#endif
