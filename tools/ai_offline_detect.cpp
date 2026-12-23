// 离线检测：对一段 NV12 原始视频逐帧运行检测，结果写成 JSONL。用来单独验证模型和 NPU，不需要摄像头。
//
// 图片或视频先用 ffmpeg 转换，例如：
//   ffmpeg -i test.jpg -vf scale=1280:720 -pix_fmt nv12 -f rawvideo frames.nv12
//   build/ai_offline_detect frames.nv12 1280 720 result.jsonl
// 识别车牌时依次加上车牌检测模型和车牌识别模型，模型的转换方法见 tools/plate/README.md：
//   build/ai_offline_detect frames.nv12 1280 720 result.jsonl plate_detect.rknn plate_rec.rknn

#include "nodes/AiInferNode.hpp"
#include "nodes/AiResultSink.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include <linux/videodev2.h>

int main(int argc, char **argv)
{
    if (argc < 5 || argc > 7) {
        std::fprintf(stderr, "usage: %s FRAMES.nv12 WIDTH HEIGHT OUTPUT.jsonl [MODEL.rknn [PLATE_MODEL.rknn]]\n", argv[0]);
        return 2;
    }

    media::MediaFrame frame;
    frame.format = V4L2_PIX_FMT_NV12;
    frame.width = static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 10));
    frame.height = static_cast<std::uint32_t>(std::strtoul(argv[3], nullptr, 10));
    frame.stride_y = frame.width;
    frame.stride_uv = frame.width;
    frame.size = static_cast<std::size_t>(frame.width) * frame.height * 3U / 2U;

    std::ifstream input(argv[1], std::ios::binary);
    if (!input) {
        std::fprintf(stderr, "ai_offline_detect: cannot open %s\n", argv[1]);
        return 1;
    }
    nodes::AiInferNode ai;
    if (!ai.open(argc > 5 ? argv[5] : "", frame, argc > 6 ? argv[6] : "")) {
        std::fprintf(stderr, "ai_offline_detect: %s\n", ai.error().c_str());
        return 1;
    }
    nodes::AiResultSink sink;
    if (!sink.open(argv[4])) {
        std::fprintf(stderr, "ai_offline_detect: cannot open %s\n", argv[4]);
        return 1;
    }

    std::vector<char> buffer(frame.size);
    frame.data = buffer.data();
    for (; input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())); ++frame.seq) {
        nodes::AiResult result;
        if (!ai.infer(frame, result)) {
            std::fprintf(stderr, "ai_offline_detect: frame %llu: %s\n", static_cast<unsigned long long>(frame.seq),
                         ai.error().c_str());
            return 1;
        }
        if (!sink.write(result)) {
            std::fprintf(stderr, "ai_offline_detect: cannot write %s\n", argv[4]);
            return 1;
        }
        for (const nodes::AiDetection &item : result.detections) {
            std::printf("frame=%llu %s %.2f x=%d y=%d w=%d h=%d", static_cast<unsigned long long>(frame.seq), item.label,
                        static_cast<double>(item.score), item.x, item.y, item.width, item.height);
            if (item.plate) {
                std::printf(" %s %s%s %.2f", item.plate->text.c_str(), item.plate->color, item.plate->double_line ? "双层" : "",
                            static_cast<double>(item.plate->confidence));
            }
            std::printf("\n");
        }
    }
    if (input.gcount() != 0) {
        std::fprintf(stderr, "ai_offline_detect: the last frame is incomplete, check the size\n");
        return 1;
    }

    const nodes::AiInferNode::Stats &stats = ai.stats();
    if (stats.frames == 0U) {
        std::fprintf(stderr, "ai_offline_detect: no frames in %s\n", argv[1]);
        return 1;
    }
    const auto frames = static_cast<double>(stats.frames);
    std::printf("ai_offline_detect: frames=%llu prepare_avg_ms=%.2f npu_avg_ms=%.2f decode_avg_ms=%.2f\n",
                static_cast<unsigned long long>(stats.frames), stats.prepare_ms / frames, stats.npu_ms / frames,
                stats.decode_ms / frames);
    if (stats.plates > 0U) {
        std::printf("ai_offline_detect: plates=%llu read_avg_ms=%.2f\n", static_cast<unsigned long long>(stats.plates),
                    stats.read_ms / static_cast<double>(stats.plates));
    }
    return 0;
}
