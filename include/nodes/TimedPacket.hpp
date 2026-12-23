#ifndef RECORD_DEVICE_APP_NODES_TIMED_PACKET_HPP
#define RECORD_DEVICE_APP_NODES_TIMED_PACKET_HPP

#include "nodes/PacketWriter.hpp"

#include <cstdint>

namespace nodes {

// 编码后的一帧画面或声音，带采集时刻。画面和声音用同一个时钟，才能对齐。
struct TimedPacket {
    PacketBuffer data;
    std::int64_t time_us = 0;  // CLOCK_MONOTONIC
    bool audio = false;
    bool keyframe = false;
};

}  // namespace nodes

#endif
