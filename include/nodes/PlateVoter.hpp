#ifndef RECORD_DEVICE_APP_NODES_PLATE_VOTER_HPP
#define RECORD_DEVICE_APP_NODES_PLATE_VOTER_HPP

#include "nodes/AiDetection.hpp"

#include <cstdint>
#include <deque>
#include <list>
#include <string>
#include <vector>

namespace nodes {

struct PlateVoterConfig {
    std::int64_t window_ms = 5000;   // 只统计最近这么久的识别结果
    std::uint32_t min_votes = 3;     // 同一个车牌号至少识别到这么多次才确认
    float min_score = 0.8F;          // 概率低于这个值的结果不参与投票
    std::int64_t repeat_ms = 60000;  // 确认后这么久没再看到，下次出现才算新的一次
};

// 把逐帧的识别结果合并成“一辆车一条”。
//
// 不跟踪位置：记录仪随人晃动，按位置容易跟丢，车牌号本身就能区分车辆。
//   相同或只差一个字的，归为同一辆车，得票最多的作为车牌号；
//   同一帧中的两个车牌一定是两辆车，不合并。
// 已知限制：车牌只差一个字的两辆车在几秒内先后出现时，可能被当成一辆。
class PlateVoter {
public:
    struct Vehicle {
        std::string text;
        const char *color = "";
        bool double_line = false;
        float score = 0.0F;  // 投给这个车牌号的结果中，最高的概率
        std::int64_t first_seen_ms = 0;
        std::int64_t last_seen_ms = 0;
    };

    struct Sighting {
        const Vehicle *vehicle;  // 下次调用 update 前有效
        bool first;              // 刚刚确认；之后再看到时为 false
    };

    explicit PlateVoter(const PlateVoterConfig &config = {}) : config_(config) {}

    // 按时间顺序送入每一帧的检测结果，返回这一帧中看到的已确认车辆
    std::vector<Sighting> update(std::int64_t time_ms, const std::vector<AiDetection> &detections);

private:
    struct Vote {
        std::int64_t time_ms;
        PlateInfo plate;
    };

    struct Group {
        Vehicle vehicle;  // 确认之前，text 是目前得票最多的
        bool confirmed = false;
        std::deque<Vote> votes;
        std::int64_t updated_ms = -1;  // 最近一次归入识别结果的帧
    };

    void expire(std::int64_t time_ms);
    Group *findGroup(std::int64_t time_ms, const std::string &text, bool exact);
    void addVote(Group &group, std::int64_t time_ms, const PlateInfo &plate);
    bool elect(Group &group) const;

    PlateVoterConfig config_;
    std::list<Group> groups_;
};

// 把 UTF-8 文本拆成单个的字
std::vector<std::string> splitCharacters(const std::string &text);

// 普通车牌 7 个字，新能源和部分武警车牌 8 个字。其他长度一定没认全
bool isCompletePlate(const std::string &text);

}  // namespace nodes

#endif
