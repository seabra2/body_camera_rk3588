#ifndef RECORD_DEVICE_APP_NODES_TS_WRITER_HPP
#define RECORD_DEVICE_APP_NODES_TS_WRITER_HPP

#include "media/MediaPacket.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nodes {

// 把编码后的画面（Annex B 格式）和声音（ADTS 封装的 AAC）打包成 MPEG-TS，每一帧都带时间戳。
//
// 裸码流里没有时间，ffmpeg 只能按固定帧率推算，掉帧之后画面和声音就会错开。改用 TS 之后，
// ffmpeg 直接使用采集时的时间，两路数据还可以共用一条管道。
// 只支持一路画面和最多一路声音，画面不能有 B 帧（显示顺序和编码顺序相同）。
class TsWriter {
public:
    using Bytes = std::vector<std::uint8_t>;

    static constexpr std::size_t kPacketSize = 188;

    TsWriter(media::VideoCodec codec, bool audio);

    // 返回一帧对应的若干个完整的 TS 包。time_us 从 0 开始，每一路内部要递增。
    // 关键帧前面会带上节目信息，所以从任意一个关键帧开始都能播放。
    Bytes video(const void *data, std::size_t size, bool keyframe, std::int64_t time_us);
    Bytes audio(const void *data, std::size_t size, std::int64_t time_us);

private:
    struct Track {
        std::uint16_t pid;
        std::uint8_t counter;  // 每个包加 1，接收方用它发现丢包
    };

    void addSection(Bytes &out, Track &track, const Bytes &section);
    void addFrame(Bytes &out, Track &track, std::uint8_t stream_id, const void *data, std::size_t size,
                  std::int64_t time_us, bool is_video, bool keyframe);

    Bytes program_table_;  // PAT：节目信息表在哪个 PID
    Bytes stream_table_;   // PMT：有哪几路数据，各是什么格式
    Track program_track_;
    Track stream_track_;
    Track video_track_;
    Track audio_track_;
};

}  // namespace nodes

#endif
