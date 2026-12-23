#ifndef RECORD_DEVICE_APP_NODES_AI_RATE_CONTROLLER_HPP
#define RECORD_DEVICE_APP_NODES_AI_RATE_CONTROLLER_HPP

#include <cstdint>

namespace nodes {

struct AiRateConfig {
    bool enabled = true;
    std::uint32_t base_interval = 1;  // 正常时每隔几帧检测一次
    std::uint32_t max_interval = 15;  // 最慢时每隔几帧检测一次
    double hot_c = 80.0;              // 达到这个温度就减慢
    double cool_c = 72.0;             // 降到这个温度以下才算恢复
};

// 决定每隔几帧检测一次。温度高、AI 处理不过来或录像队列满时加大间隔，恢复后再减小。
//
// 每次加倍或减半，在 base_interval 和 max_interval 之间。录像优先：录像队列满时直接降到最慢。
// 恢复要连续正常一段时间；刚恢复又变慢，说明余量不够，下次多等一倍时间，避免来回变化。
class AiRateController {
public:
    struct Sample {
        std::int64_t time_ms = 0;
        double temperature_c = -1.0;     // 小于 0 表示读不到，不参与判断
        std::uint64_t ai_sent = 0;       // 以下三项都是累计值
        std::uint64_t ai_dropped = 0;    // AI 来不及处理而丢掉的帧
        std::uint64_t record_waits = 0;  // 录像队列满、采集要等待的次数
    };

    AiRateController() : AiRateController(AiRateConfig{}) {}
    explicit AiRateController(const AiRateConfig &config);

    // 大约每秒调用一次。返回间隔有没有变化
    bool update(const Sample &sample);

    std::uint32_t interval() const { return interval_; }
    // 比正常时慢的原因：record_busy、temperature、ai_busy，没有减慢时为空
    const char *reason() const { return reason_; }

    // window_ms 内至少要检测 min_votes 次，间隔最大是多少帧
    static std::uint32_t maxIntervalForVotes(std::uint32_t fps, std::int64_t window_ms, std::uint32_t min_votes);

private:
    bool slowDown(std::int64_t now_ms, std::uint32_t interval, const char *reason);

    AiRateConfig config_;
    std::uint32_t interval_ = 1;
    const char *reason_ = "";
    Sample last_;
    bool started_ = false;
    int busy_samples_ = 0;            // AI 连续几次处理不过来
    std::int64_t slowed_ms_ = 0;      // 最近一次减慢的时间
    std::int64_t healthy_ms_ = 0;     // 从什么时候开始一直正常
    std::int64_t recovered_ms_ = -1;  // 最近一次恢复的时间
    std::int64_t recover_wait_ms_ = 0;
};

}  // namespace nodes

#endif
