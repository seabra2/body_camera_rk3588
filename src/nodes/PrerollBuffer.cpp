#include "nodes/PrerollBuffer.hpp"

#include <algorithm>
#include <iterator>

namespace nodes {

PrerollBuffer::PrerollBuffer(std::int64_t keep_us, std::size_t max_bytes) : keep_us_(keep_us), max_bytes_(max_bytes) {}

void PrerollBuffer::add(const TimedPacket &packet)
{
    if (video_.empty() && !packet.keyframe) {
        return;  // 前面没有关键帧，留着也播放不了
    }
    if (packet.audio) {
        audio_.push_back(packet);
    } else {
        video_.push_back(packet);
        video_bytes_ += packet.data->size();
    }
    trim();
}

void PrerollBuffer::trim()
{
    while (!video_.empty()) {
        const auto next =
            std::find_if(video_.begin() + 1, video_.end(), [](const TimedPacket &packet) { return packet.keyframe; });
        const bool too_big = video_bytes_ > max_bytes_;
        // 去掉最旧的一组之后，剩下的仍然够长才能去掉
        if (!too_big && (next == video_.end() || video_.back().time_us - next->time_us < keep_us_)) {
            break;
        }
        for (auto packet = video_.begin(); packet != next; ++packet) {
            video_bytes_ -= packet->data->size();
        }
        video_.erase(video_.begin(), next);
    }
    while (!audio_.empty() && (video_.empty() || audio_.front().time_us < video_.front().time_us)) {
        audio_.pop_front();
    }
}

std::vector<TimedPacket> PrerollBuffer::take()
{
    std::vector<TimedPacket> packets;
    packets.reserve(video_.size() + audio_.size());
    std::merge(video_.begin(), video_.end(), audio_.begin(), audio_.end(), std::back_inserter(packets),
               [](const TimedPacket &a, const TimedPacket &b) { return a.time_us < b.time_us; });
    video_.clear();
    audio_.clear();
    video_bytes_ = 0;
    return packets;
}

}  // namespace nodes
