#ifndef RECORD_DEVICE_APP_NODES_FFMPEG_MUXER_HPP
#define RECORD_DEVICE_APP_NODES_FFMPEG_MUXER_HPP

#include "media/MediaPacket.hpp"
#include "nodes/PacketWriter.hpp"
#include "nodes/ProcessNode.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace nodes {

struct FfmpegMuxerConfig {
    std::string tool = "ffmpeg";
    std::string output;  // MP4 文件路径或 rtsp:// 地址。分段时是带 %03d 的文件名
    std::uint32_t segment_seconds = 0;  // 大于 0 时 MP4 每隔这么久在关键帧处换一个文件
    media::VideoCodec codec = media::VideoCodec::H264;
    std::uint32_t fps = 30;
    bool rtsp = false;
    bool audio = false;
    std::string audio_bitrate = "64k";  // 只有推流会重新编码音频
};

// 一个封装用的 ffmpeg 进程，除推流的音频外都不重新编码。
// 视频和音频各用一条匿名管道送进去：子进程退出时写端立即得到错误，不会像命名管道那样卡在打开处。
class FfmpegMuxer {
public:
    explicit FfmpegMuxer(std::size_t max_video_bytes);
    ~FfmpegMuxer();

    // 启动前就可以往 video() 和 audio() 里放数据
    bool start(const FfmpegMuxerConfig &config);
    PacketWriter &video() { return video_; }
    PacketWriter &audio() { return audio_; }
    bool running() { return process_.running(); }

    // 送完剩余数据并等 ffmpeg 正常退出，timeout_ms 为负表示一直等。超时会强制结束。
    bool finish(int timeout_ms);
    void abort();

    static std::vector<std::string> buildArgs(const FfmpegMuxerConfig &config);

private:
    PacketWriter video_;
    PacketWriter audio_;
    ProcessNode process_;
    bool started_ = false;
};

}  // namespace nodes

#endif
