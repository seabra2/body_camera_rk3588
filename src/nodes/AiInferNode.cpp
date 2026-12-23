#include "nodes/AiInferNode.hpp"

#include "nodes/YoloDecoder.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <utility>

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

// 角点可能稍微超出画面，框只保留画面内的部分
AiDetection toDetection(const PlateBox &plate, const media::MediaFrame &frame)
{
    const auto pixel = [](float value, std::uint32_t limit) {
        return static_cast<int>(std::lround(std::clamp(value, 0.0F, static_cast<float>(limit))));
    };
    AiDetection item;
    item.class_id = plate.double_line ? 1 : 0;
    item.label = "plate";
    item.score = plate.score;
    item.x = pixel(plate.left, frame.width);
    item.y = pixel(plate.top, frame.height);
    item.width = pixel(plate.right, frame.width) - item.x;
    item.height = pixel(plate.bottom, frame.height) - item.y;
    return item;
}

}  // namespace

bool AiInferNode::open(const std::string &model_path, const media::MediaFrame &source_format,
                       const std::string &plate_model_path)
{
    const std::string path = model_path.empty() ? RECORD_APP_DETECTOR_MODEL_PATH : model_path;

    close();
    if (!model_.open(path)) {
        error_ = model_.error();
        return false;
    }
    const bool is_plate_detector = isPlateDetector(model_.outputs(), model_.inputWidth(), model_.inputHeight());
    if (plate_model_path.empty() && is_plate_detector) {
        error_ = "a plate reading model is also needed for " + path;
    } else if (plate_model_path.empty() && !isYoloV5(model_.outputs(), model_.inputWidth(), model_.inputHeight())) {
        error_ = "not a YOLOv5 COCO model: " + path;
    } else if (!plate_model_path.empty() && !is_plate_detector) {
        error_ = "not a plate detection model: " + path;
    } else if (!plate_model_path.empty() && !openPlateReader(plate_model_path)) {
        // error_ 已经写好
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

bool AiInferNode::openPlateReader(const std::string &path)
{
    if (!plate_reader_.open(path)) {
        error_ = plate_reader_.error();
        return false;
    }
    if (!isPlateReader(plate_reader_.outputs())) {
        error_ = "not a plate reading model: " + path;
        return false;
    }
    cropper_.emplace(plate_reader_.inputWidth(), plate_reader_.inputHeight());
    std::printf("ai: plate_model=%s input=%ux%u\n", path.c_str(), plate_reader_.inputWidth(), plate_reader_.inputHeight());
    return true;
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
    std::vector<PlateBox> plates;
    if (cropper_) {
        plates = decodePlates(model_.outputs(), model_.inputWidth(), letterbox_.map());
    } else {
        result.detections = decodeYoloV5(model_.outputs(), model_.inputWidth(), letterbox_.map());
    }
    const auto decoded = Clock::now();
    if (!readPlates(frame, plates, result.detections)) {
        result.detections.clear();
        return false;
    }

    ++stats_.frames;
    stats_.prepare_ms += elapsedMs(start, prepared);
    stats_.npu_ms += elapsedMs(prepared, inferred);
    stats_.decode_ms += elapsedMs(inferred, decoded);
    stats_.read_ms += elapsedMs(decoded, Clock::now());
    return true;
}

bool AiInferNode::readPlates(const media::MediaFrame &frame, const std::vector<PlateBox> &plates,
                             std::vector<AiDetection> &detections)
{
    for (const PlateBox &plate : plates) {
        AiDetection item = toDetection(plate, frame);
        const std::uint8_t *const image = cropper_->crop(frame, plate.corners, plate.double_line);
        if (item.width <= 0 || item.height <= 0 || !image) {
            continue;  // 落在灰边里，或者角点不成形状，是误检
        }
        if (!plate_reader_.run(image)) {
            error_ = plate_reader_.error();
            return false;
        }
        item.plate = readPlate(plate_reader_.outputs());
        item.plate->double_line = plate.double_line;
        item.plate->corners = plate.corners;
        detections.push_back(std::move(item));
        ++stats_.plates;
    }
    return true;
}

void AiInferNode::close()
{
    model_.close();
    plate_reader_.close();
    cropper_.reset();
    letterbox_ = {};
    stats_ = {};
}

}  // namespace nodes
