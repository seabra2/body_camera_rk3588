#include "nodes/AiRateController.hpp"

#include <algorithm>

namespace nodes {

namespace {

constexpr std::int64_t kSettleMs = 5000;  // 减慢之后，等效果出来再决定要不要继续减慢
constexpr std::int64_t kRecoverMs = 10000;
constexpr std::int64_t kMaxRecoverMs = 160000;
constexpr int kBusySamples = 2;

}  // namespace

AiRateController::AiRateController(const AiRateConfig &config) : config_(config), recover_wait_ms_(kRecoverMs)
{
    config_.base_interval = std::max(1U, config_.base_interval);
    config_.max_interval = std::max(config_.base_interval, config_.max_interval);
    config_.cool_c = std::min(config_.cool_c, config_.hot_c);
    interval_ = config_.base_interval;
}

bool AiRateController::update(const Sample &sample)
{
    const Sample previous = last_;
    last_ = sample;
    if (!started_) {
        started_ = true;
        healthy_ms_ = sample.time_ms;
        return false;
    }
    if (!config_.enabled) {
        return false;
    }

    const std::int64_t now = sample.time_ms;
    const std::uint64_t sent = sample.ai_sent - previous.ai_sent;
    const std::uint64_t dropped = sample.ai_dropped - previous.ai_dropped;
    const bool record_busy = sample.record_waits > previous.record_waits;
    const bool hot = sample.temperature_c >= config_.hot_c;
    // 偶尔丢一帧是正常的，丢掉两成以上才算处理不过来
    const bool ai_busy = dropped > 0U && dropped * 5U >= sent;
    busy_samples_ = ai_busy ? busy_samples_ + 1 : 0;

    if (record_busy || hot || ai_busy || sample.temperature_c >= config_.cool_c) {
        healthy_ms_ = now;
    }
    if (record_busy) {
        return slowDown(now, config_.max_interval, "record_busy");
    }
    if (hot || busy_samples_ >= kBusySamples) {
        const bool settled = interval_ == config_.base_interval || now - slowed_ms_ >= kSettleMs;
        return settled && slowDown(now, interval_ > config_.max_interval / 2U ? config_.max_interval : interval_ * 2U,
                                   hot ? "temperature" : "ai_busy");
    }
    if (interval_ > config_.base_interval && now - healthy_ms_ >= recover_wait_ms_) {
        interval_ = std::max(config_.base_interval, interval_ / 2U);
        reason_ = interval_ > config_.base_interval ? reason_ : "";
        healthy_ms_ = now;
        recovered_ms_ = now;
        return true;
    }
    if (recovered_ms_ >= 0 && now - recovered_ms_ >= recover_wait_ms_) {
        recovered_ms_ = -1;  // 恢复后一直稳定，下次不用多等
        recover_wait_ms_ = kRecoverMs;
    }
    return false;
}

bool AiRateController::slowDown(std::int64_t now_ms, std::uint32_t interval, const char *reason)
{
    if (interval <= interval_) {
        return false;
    }
    if (recovered_ms_ >= 0) {
        recover_wait_ms_ = std::min(recover_wait_ms_ * 2, kMaxRecoverMs);
        recovered_ms_ = -1;
    }
    interval_ = interval;
    reason_ = reason;
    slowed_ms_ = now_ms;
    return true;
}

std::uint32_t AiRateController::maxIntervalForVotes(std::uint32_t fps, std::int64_t window_ms, std::uint32_t min_votes)
{
    // 多留一次，个别帧没认出来时仍然够
    const std::int64_t frames = std::int64_t{fps} * std::max<std::int64_t>(window_ms, 0) / 1000 / (std::int64_t{min_votes} + 1);
    return static_cast<std::uint32_t>(std::min<std::int64_t>(std::max<std::int64_t>(frames, 1), UINT32_MAX));
}

}  // namespace nodes
