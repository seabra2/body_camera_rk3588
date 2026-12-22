#include "nodes/AiInferNode.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>

#ifndef RECORD_APP_DETECTOR_MODEL_PATH
#define RECORD_APP_DETECTOR_MODEL_PATH ""
#endif

namespace nodes {

namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point from, Clock::time_point to)
{
    return std::chrono::duration<double, std::milli>(to - from).count();
}

}  // namespace

bool AiInferNode::open(const std::string &model_path, const media::MediaFrame &source_format)
{
    const std::string path = model_path.empty() ? RECORD_APP_DETECTOR_MODEL_PATH : model_path;

    close();
    if (!model_.open(path)) {
        error_ = model_.error();
        return false;
    }
    if (!isYoloV5(model_.outputs(), model_.inputWidth(), model_.inputHeight())) {
        error_ = "not a YOLOv5 COCO model: " + path;
    } else if (!letterbox_.open(source_format, model_.inputWidth(), model_.inputHeight())) {
        error_ = "unsupported frame format";
    } else {
        std::printf("ai: model=%s input=%ux%u\n", path.c_str(), model_.inputWidth(), model_.inputHeight());
        return true;
    }
    close();
    errno = ENOTSUP;
    return false;
}

bool AiInferNode::infer(const media::MediaFrame &frame, AiResult &result)
{
    result.frame_seq = frame.seq;
    result.pts_ms = frame.pts_ms;
    result.detections.clear();

    const auto start = Clock::now();
    const std::uint8_t *const rgb = letterbox_.convert(frame);
    if (!rgb) {
        error_ = "unexpected frame format";
        return false;
    }
    const auto prepared = Clock::now();
    if (!model_.run(rgb)) {
        error_ = model_.error();
        return false;
    }
    const auto inferred = Clock::now();
    result.detections = decodeYoloV5(model_.outputs(), model_.inputWidth(), letterbox_.map());

    ++stats_.frames;
    stats_.prepare_ms += elapsedMs(start, prepared);
    stats_.npu_ms += elapsedMs(prepared, inferred);
    stats_.decode_ms += elapsedMs(inferred, Clock::now());
    return true;
}

void AiInferNode::close()
{
    model_.close();
    letterbox_ = {};
    stats_ = {};
}

}  // namespace nodes
