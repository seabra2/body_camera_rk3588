#ifndef RECORD_DEVICE_APP_NODES_AI_INFER_NODE_HPP
#define RECORD_DEVICE_APP_NODES_AI_INFER_NODE_HPP

#include "media/MediaFrame.hpp"
#include "nodes/Letterbox.hpp"
#include "nodes/RknnModel.hpp"
#include "nodes/YoloDecoder.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace nodes {

struct AiResult {
    std::uint64_t frame_seq = 0;
    std::int64_t pts_ms = 0;
    std::vector<AiDetection> detections;
};

// 目标检测：缩放补边 -> NPU 推理 -> 解出检测框
class AiInferNode {
public:
    // 各步骤的累计耗时，用来判断瓶颈在 CPU 还是 NPU
    struct Stats {
        std::uint64_t frames = 0;
        double prepare_ms = 0.0;
        double npu_ms = 0.0;
        double decode_ms = 0.0;
    };

    // model_path 为空时使用编译时指定的模型
    bool open(const std::string &model_path, const media::MediaFrame &source_format);
    // 失败时 result 中没有检测框；可以继续处理下一帧
    bool infer(const media::MediaFrame &frame, AiResult &result);
    void close();

    const Stats &stats() const { return stats_; }
    const std::string &error() const { return error_; }  // 最近一次失败的原因

private:
    RknnModel model_;
    Letterbox letterbox_;
    Stats stats_;
    std::string error_;
};

}  // namespace nodes

#endif
