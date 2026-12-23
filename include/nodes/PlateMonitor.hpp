#ifndef RECORD_DEVICE_APP_NODES_PLATE_MONITOR_HPP
#define RECORD_DEVICE_APP_NODES_PLATE_MONITOR_HPP

#include "nodes/PlateVoter.hpp"
#include "nodes/PlateWatchlist.hpp"
#include "nodes/ProcessNode.hpp"
#include "nodes/UniqueFd.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace nodes {

struct PlateMonitorConfig {
    PlateVoterConfig voter;
    std::string watchlist_path;  // 空表示没有名单
    std::string mark_script;     // record_app_control.sh 的路径，空表示不能标记重点
    int mark_retry_ms = 1000;
    int mark_timeout_ms = 10000;
};

// 一次录像中出现的车辆：确认车牌号，比对名单，每辆车写一行记录；命中名单时在后台把录像标记为重点。
//
// 记录文件与录像同名：a.mp4 的记录在 a_plates.jsonl。其中的时间从录像开头算起，
// 分段时用 scripts/find_plate.py 换算成“哪个文件的第几秒”。
// 这里出任何错都只打印提示，不影响录像和检测。
class PlateMonitor {
public:
    struct Hit {
        std::string id;  // 与记录中的编号相同，空表示还没有命中过
        std::string plate;
        std::string reason;
        std::string time;
    };

    struct Stats {
        std::uint64_t readings = 0;  // 逐帧识别到的次数
        std::uint64_t vehicles = 0;  // 去重后的车辆数
        std::uint64_t hits = 0;
        std::uint64_t marks = 0;  // 标记重点成功的次数
    };

    void open(const PlateMonitorConfig &config);
    // 开始录像时调用，早于 process
    void beginRecording(const std::string &mp4_path);

    // 由 AI 线程对每一帧调用。time_us 是采集时刻，record_start_us 是录像开头的采集时刻，
    // segments 是录像现在有几个分段，0 表示文件还没有出现。返回 true 表示有新的记录
    bool process(std::int64_t time_us, const std::vector<AiDetection> &detections, std::int64_t record_start_us,
                 unsigned segments);
    // AI 线程结束、录像文件保存完之后调用：等没做完的标记
    void finish(unsigned segments, int timeout_ms = 5000);

    // 可以在其他线程中调用
    Hit lastHit() const;
    // 最近的 20 条记录，新的在前，JSON 数组，供预览网页显示
    std::string recentJson() const;
    const Stats &stats() const { return stats_; }  // 在 finish 之后使用

private:
    using Clock = std::chrono::steady_clock;

    void record(const PlateVoter::Vehicle &vehicle, const std::string *reason, std::int64_t video_ms);
    void updateMark(unsigned segments);

    PlateMonitorConfig config_;
    PlateVoter voter_;
    PlateWatchlist watchlist_;
    std::string recording_;  // 录像文件名，不带目录
    std::string log_path_;
    UniqueFd log_;
    Stats stats_;

    // 标记重点。脚本只标记当前分段和前一段，所以换到新的分段后，车还在画面里就要再标一次
    ProcessNode mark_;
    bool marking_ = false;
    bool mark_wanted_ = false;
    unsigned marking_segments_ = 0;  // 正在执行的标记是在有几个分段时开始的
    unsigned marked_segments_ = 0;   // 已经标记到第几个分段
    int mark_failures_ = 0;
    Clock::time_point mark_deadline_;
    Clock::time_point mark_retry_at_;

    mutable std::mutex mutex_;
    Hit last_hit_;
    std::deque<std::string> recent_;
};

}  // namespace nodes

#endif
