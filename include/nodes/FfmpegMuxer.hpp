#ifndef RECORD_DEVICE_APP_NODES_FFMPEG_MUXER_HPP
#define RECORD_DEVICE_APP_NODES_FFMPEG_MUXER_HPP

#include "media/MediaPacket.hpp"
#include "nodes/PacketWriter.hpp"
#include "nodes/ProcessNode.hpp"
#include "nodes/TimedPacket.hpp"
#include "nodes/TsWriter.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nodes {

struct FfmpegMuxerConfig {
    std::string tool = "ffmpeg";
    std::string output;  // MP4 文件路径或 rtsp:// 地址。分段时是带 %03d 的文件名
    std::uint32_t segment_seconds = 0;  // 大于 0 时 MP4 每隔这么久在关键帧处换一个文件
    std::string segment_list;  // 分段时，把每段的文件名和起止秒数写到这个 CSV 文件，空表示不写
    media::VideoCodec codec = media::VideoCodec::H264;
    bool rtsp = false;
    bool audio = false;  // 为 true 时必须真的有声音送来，否则 ffmpeg 会因为不知道声音的参数而失败
    std::string audio_bitrate = "64k";  // 只有推流会重新编码音频
};

// 一个封装用的 ffmpeg 进程，除推流的音频外都不重新编码。
// 画面和声音带着采集时间打包成 MPEG-TS，从一条匿名管道送进去：子进程退出时写端立即得到错误，
// 不会像命名管道那样卡在打开处。
class FfmpegMuxer {
public:
    explicit FfmpegMuxer(std::size_t max_queued_bytes);
    ~FfmpegMuxer();

    bool start(const FfmpegMuxerConfig &config);
    // 启动后才能写，画面和声音可以来自不同线程。从第一个关键帧开始，更早的数据会被忽略。
    // 队列满时最多等待 timeout_ms，返回 false 表示已失败、已结束或等待超时。
    bool write(const TimedPacket &packet, int timeout_ms);
    bool failed() const { return writer_.failed(); }
    bool running() { return process_.running(); }
    PacketWriter::Stats stats() const { return writer_.stats(); }
    std::size_t unreadBytes() const { return writer_.unreadBytes(); }

    // 送完剩余数据并等 ffmpeg 正常退出，timeout_ms 为负表示一直等。超时会强制结束。
    bool finish(int timeout_ms);
    void abort();

    static std::vector<std::string> buildArgs(const FfmpegMuxerConfig &config);

private:
    PacketWriter writer_;
    ProcessNode process_;
    std::mutex mutex_;  // 保护下面三项，并保证打包和入队的顺序一致
    std::unique_ptr<TsWriter> packer_;
    bool audio_ = false;
    std::int64_t start_us_ = -1;  // 第一个关键帧的时刻
};

}  // namespace nodes

#endif
