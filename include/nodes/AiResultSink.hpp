#ifndef RECORD_DEVICE_APP_NODES_AI_RESULT_SINK_HPP
#define RECORD_DEVICE_APP_NODES_AI_RESULT_SINK_HPP

#include "nodes/AiInferNode.hpp"

#include <fstream>
#include <string>

namespace nodes {

// 把检测结果写成 JSONL，每行对应一帧；没有检测到目标的帧也写一行
class AiResultSink {
public:
    bool open(const std::string &path);
    bool write(const AiResult &result);

    const std::string &path() const { return path_; }

private:
    std::ofstream file_;
    std::string path_;
};

}  // namespace nodes

#endif
