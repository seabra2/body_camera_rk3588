#include "nodes/PrerollBuffer.hpp"

#include <algorithm>

namespace nodes {

namespace {

// 声音是一批一批到达的，比画面多留一些，取出时再按时间对齐
constexpr std::chrono::seconds kAudioMargin{1};

}  // namespace

PrerollBuffer::PrerollBuffer(std::chrono::milliseconds keep, std::size_t max_bytes, std::chrono::microseconds audio_frame)
    : keep_(keep), max_bytes_(max_bytes), audio_frame_(audio_frame)
{
}

void PrerollBuffer::addVideo(const PacketBuffer &packet, bool keyframe, Clock::time_point now)
{
    if (video_.empty() && !keyframe) {
        return;  // 前面没有关键帧，留着也播放不了
    }
    video_.push_back({packet, now, keyframe});
    video_bytes_ += packet->size();
    trimVideo(now);
    trimAudio(now);
}

void PrerollBuffer::addAudio(const PacketBuffer &packet, Clock::time_point now)
{
    audio_.push_back({packet, now, false});
    trimAudio(now);
}

void PrerollBuffer::trimVideo(Clock::time_point now)
{
    while (!video_.empty()) {
        const auto next = std::find_if(video_.begin() + 1, video_.end(), [](const Entry &entry) { return entry.keyframe; });
        const bool too_big = video_bytes_ > max_bytes_;
        // 去掉最旧的一组之后，剩下的仍然够长才能去掉
        if (!too_big && (next == video_.end() || now - next->time < keep_)) {
            return;
        }
        for (auto entry = video_.begin(); entry != next; ++entry) {
            video_bytes_ -= entry->packet->size();
        }
        video_.erase(video_.begin(), next);
    }
}

void PrerollBuffer::trimAudio(Clock::time_point now)
{
    const Clock::time_point oldest = (video_.empty() ? now : video_.front().time) - kAudioMargin;
    while (!audio_.empty() && audio_.front().time < oldest) {
        audio_.pop_front();
    }
}

PrerollBuffer::Content PrerollBuffer::take(Clock::time_point now)
{
    Content content;
    if (!video_.empty()) {
        const Clock::time_point start = video_.front().time;
        content.duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - start);

        // 声音每攒够一个周期才到达一批，到达时刻不能直接当成录音时刻。同一批中最后一帧延迟最小，
        // 以它为准，按每帧的固定时长推算其他帧录完的时刻。只用缓冲中的几秒计算，两个时钟的误差不会累积。
        Clock::duration first_end = Clock::duration::max();
        for (std::size_t i = 0; i < audio_.size(); ++i) {
            first_end = std::min(first_end, audio_[i].time.time_since_epoch() - audio_frame_ * static_cast<int>(i));
        }
        for (std::size_t i = 0; i < audio_.size(); ++i) {
            const Clock::time_point begin{first_end + audio_frame_ * (static_cast<int>(i) - 1)};
            if (begin + audio_frame_ / 2 >= start) {
                content.audio.push_back(audio_[i].packet);
            }
        }
        for (const Entry &entry : video_) {
            content.video.push_back(entry.packet);
        }
    }
    video_.clear();
    audio_.clear();
    video_bytes_ = 0;
    return content;
}

}  // namespace nodes
