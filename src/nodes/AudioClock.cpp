#include "nodes/AudioClock.hpp"

#include <algorithm>

namespace nodes {

namespace {

constexpr std::int64_t kFrameSamples = 1024;  // AAC-LC 每帧的采样数
// ffmpeg 的 AAC 编码器在一帧开头之后，还要再收到 3 帧时长的声音才会送出这一帧（在 ffmpeg 4.2 上测得）
constexpr std::int64_t kEncoderDelayFrames = 3;
constexpr std::int64_t kWindowUs = 5000000;
// 连续这么久都迟到这么多，说明中间丢了声音，而不是暂时的调度延迟
constexpr std::int64_t kLostUs = 150000;
constexpr std::int64_t kLostConfirmUs = 1000000;

}  // namespace

AudioClock::AudioClock(std::uint32_t sample_rate, std::int64_t offset_us)
    : sample_rate_(std::max(sample_rate, 1U)), offset_us_(offset_us), frame_us_(kFrameSamples * 1000000 / sample_rate_)
{
}

std::int64_t AudioClock::stamp(std::int64_t arrival_us, bool adjust)
{
    const std::int64_t elapsed_us = frames_ * kFrameSamples * 1000000 / sample_rate_;
    const std::int64_t delay_us = arrival_us - elapsed_us;
    if (frames_ == 0) {
        delay_us_ = delay_us;
    }
    ++frames_;
    if (adjust) {
        adjustDelay(arrival_us, delay_us);
    }
    return elapsed_us + delay_us_ - kEncoderDelayFrames * frame_us_ + offset_us_;
}

void AudioClock::adjustDelay(std::int64_t arrival_us, std::int64_t delay_us)
{
    if (delay_us - delay_us_ <= kLostUs) {
        late_since_us_ = -1;
    } else if (late_since_us_ < 0) {
        late_since_us_ = arrival_us;
        late_delay_us_ = delay_us;
    } else {
        late_delay_us_ = std::min(late_delay_us_, delay_us);
        if (arrival_us - late_since_us_ >= kLostConfirmUs) {
            delay_us_ = late_delay_us_;
            late_since_us_ = -1;
            recent_.clear();
        }
    }

    recent_.push_back({arrival_us, delay_us});
    while (arrival_us - recent_.front().arrival_us > kWindowUs) {
        recent_.pop_front();
    }
    const auto best = std::min_element(recent_.begin(), recent_.end(),
                                       [](const Delay &a, const Delay &b) { return a.delay_us < b.delay_us; });
    // 每帧最多调整半帧，时间不会倒退
    delay_us_ += std::clamp(best->delay_us - delay_us_, -frame_us_ / 2, frame_us_ / 2);
}

}  // namespace nodes
