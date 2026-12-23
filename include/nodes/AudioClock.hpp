#ifndef RECORD_DEVICE_APP_NODES_AUDIO_CLOCK_HPP
#define RECORD_DEVICE_APP_NODES_AUDIO_CLOCK_HPP

#include <cstdint>
#include <deque>

namespace nodes {

// 推算每帧声音是什么时刻录下的。
//
// 编码后的 AAC 不带时间，而且一批一批到达，到达时刻不能直接使用。每帧的时长是固定的，所以按帧数计时，
// 再用到达时刻校正：声音不可能在录下之前到达，最近几秒中延迟最小的一帧最接近真实情况，以它为准。
// 这样既不受调度影响，又能跟上声卡和系统时钟的误差；录音中断、丢了一段时，之后的时间也会跳过这一段。
class AudioClock {
public:
    AudioClock(std::uint32_t sample_rate, std::int64_t offset_us);

    // 每到一帧调用一次，返回这一帧开头的录音时刻，严格递增。
    // 停止录音时编码器会提前送出剩余的帧，这时 adjust 为 false，只按帧数计时。
    std::int64_t stamp(std::int64_t arrival_us, bool adjust = true);

private:
    struct Delay {
        std::int64_t arrival_us;
        std::int64_t delay_us;
    };

    void adjustDelay(std::int64_t arrival_us, std::int64_t delay_us);

    std::uint32_t sample_rate_;
    std::int64_t offset_us_;
    std::int64_t frame_us_;
    std::int64_t frames_ = 0;
    std::int64_t delay_us_ = 0;  // 当前采用的延迟：到达时刻减去按帧数算出的时刻
    std::deque<Delay> recent_;
    std::int64_t late_since_us_ = -1;  // 从这时起，每一帧都明显迟到
    std::int64_t late_delay_us_ = 0;
};

}  // namespace nodes

#endif
