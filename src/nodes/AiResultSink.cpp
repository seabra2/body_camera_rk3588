#include "nodes/AiResultSink.hpp"

#include "nodes/Json.hpp"
#include "nodes/RuntimeStatus.hpp"

#include <cmath>
#include <cstdio>

namespace nodes {

bool AiResultSink::open(const std::string &path)
{
    if (!ensureParentDir(path)) {
        return false;
    }
    file_.open(path, std::ios::binary | std::ios::trunc);
    if (!file_) {
        return false;
    }
    path_ = path;
    std::printf("record_app: ai result output path: %s\n", path_.c_str());
    return true;
}

bool AiResultSink::write(const AiResult &result)
{
    std::string detections;
    for (const AiDetection &item : result.detections) {
        JsonObject box;
        box.add("x", item.x).add("y", item.y).add("width", item.width).add("height", item.height);
        JsonObject json;
        json.add("class_id", item.class_id)
            .add("label", item.label)
            .add("score", static_cast<double>(item.score))
            .raw("box", box.str());
        if (item.plate) {
            const PlateInfo &plate = *item.plate;
            std::string corners;
            for (const Point &point : plate.corners) {
                corners += (corners.empty() ? "" : ",") + std::to_string(std::lround(point.x)) + "," +
                           std::to_string(std::lround(point.y));
            }
            json.add("plate", plate.text)
                .add("plate_score", static_cast<double>(plate.confidence))
                .add("color", plate.color)
                .add("double_line", plate.double_line)
                .raw("corners", "[" + corners + "]");
        }
        detections += (detections.empty() ? "" : ",") + json.str();
    }

    JsonObject line;
    line.add("frame_seq", result.frame_seq)
        .add("pts_ms", result.pts_ms)
        .add("detection_count", result.detections.size())
        .raw("detections", "[" + detections + "]");
    file_ << line.str() << '\n' << std::flush;
    return file_.good();
}

}  // namespace nodes
