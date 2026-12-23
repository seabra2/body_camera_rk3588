#ifndef RECORD_DEVICE_APP_NODES_AI_INFER_NODE_HPP
#define RECORD_DEVICE_APP_NODES_AI_INFER_NODE_HPP

#include "media/MediaFrame.hpp"
#include "nodes/AiDetection.hpp"
#include "nodes/Letterbox.hpp"
#include "nodes/PlateCropper.hpp"
#include "nodes/PlateDecoder.hpp"
#include "nodes/RknnModel.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nodes {

struct AiResult {
    std::uint64_t frame_seq = 0;
    std::int64_t pts_ms = 0;
    std::vector<AiDetection> detections;
};

// 目标检测：缩放补边 -> NPU 推理 -> 解出检测框。
// 指定了车牌识别模型时改为识别车牌：检测出车牌后，逐个从原画面取出、拉正，再推理一次读出车牌号。
class AiInferNode {
public:
    // 各步骤的累计耗时，用来判断瓶颈在 CPU 还是 NPU
    struct Stats {
        std::uint64_t frames = 0;
        double prepare_ms = 0.0;
        double npu_ms = 0.0;
        double decode_ms = 0.0;
        std::uint64_t plates = 0;  // 识别过的车牌数
        double read_ms = 0.0;      // 取出车牌并识别
    };

    // plate_model_path 为空时 model_path 是 YOLOv5 模型，它也为空则使用编译时指定的模型；
    // 否则 model_path 是车牌检测模型，plate_model_path 是车牌识别模型。
    bool open(const std::string &model_path, const media::MediaFrame &source_format, const std::string &plate_model_path = "");
    // 失败时 result 中没有检测框；可以继续处理下一帧
    bool infer(const media::MediaFrame &frame, AiResult &result);
    void close();

    const Stats &stats() const { return stats_; }
    const std::string &error() const { return error_; }  // 最近一次失败的原因

private:
    bool openPlateReader(const std::string &path);
    bool readPlates(const media::MediaFrame &frame, const std::vector<PlateBox> &plates, std::vector<AiDetection> &detections);

    RknnModel model_;
    RknnModel plate_reader_;
    std::optional<PlateCropper> cropper_;  // 有值表示识别车牌
    Letterbox letterbox_;
    Stats stats_;
    std::string error_;
};

}  // namespace nodes

#endif
