#ifndef RECORD_DEVICE_APP_NODES_RECORD_OUTPUT_HPP
#define RECORD_DEVICE_APP_NODES_RECORD_OUTPUT_HPP

#include "media/MediaPacket.hpp"
#include "nodes/AudioCaptureNode.hpp"
#include "nodes/DiskSyncer.hpp"
#include "nodes/FfmpegMuxer.hpp"
#include "nodes/PacketWriter.hpp"
#include "nodes/PrerollBuffer.hpp"
#include "nodes/RtspOutput.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nodes {

struct RecordOutputConfig {
    std::string ffmpeg = "ffmpeg";
    media::VideoCodec codec = media::VideoCodec::H264;
    std::uint32_t bitrate = 0;
    std::string raw_path;  // 裸码流文件，空表示不保存
    std::string mp4_path;  // MP4 文件，空表示不生成；与 raw_path 至少有一个
    // 大于 0 时 MP4 按这个时长分段：a.mp4 变成 a_part000.mp4、a_part001.mp4……
    // 每段写完后，把它的起止时间记到 a_segments.csv
    std::uint32_t segment_seconds = 0;
    int sync_interval_ms = 1000;  // 每隔这么久把录像写到磁盘，0 表示交给系统决定
    // 大于 0 时先待机：只在内存中保留最近这么多秒，调用 begin() 才开始写文件。
    // 这时不能指定 raw_path 和 mp4_path
    std::uint32_t preroll_seconds = 0;
    std::string rtsp_url;         // 推流地址，空表示不推流
    int rtsp_retry_ms = 3000;
    bool audio_enabled = false;
    AudioCaptureConfig audio;
};

// 编码之后的全部输出：本地录像（裸码流、MP4）和 RTSP 推流。
//
//   编码线程 --writeVideo--+--> 裸码流队列 --> 文件
//                          +--> MP4 队列 ----> ffmpeg --> MP4
//                          +--> 推流队列 ----> ffmpeg --> RTSP
//   音频线程 --------------+--> MP4 队列、推流队列
//
// 画面和声音都带采集时刻，两个 ffmpeg 按它封装，掉帧或丢失声音之后仍然对齐。
// 只有本地录像失败才算失败。推流和麦克风出问题时录像继续。
class RecordOutput {
public:
    RecordOutput() = default;
    ~RecordOutput();

    RecordOutput(const RecordOutput &) = delete;
    RecordOutput &operator=(const RecordOutput &) = delete;

    bool open(const RecordOutputConfig &config);
    // 待机时调用：把内存中的几秒写进 mp4_path，然后继续录像
    bool begin(const std::string &mp4_path);
    // 返回 false 表示本地录像失败
    bool writeVideo(const media::EncodedVideoPacket &packet);
    // 写完剩余数据并等待文件封装完成，可以重复调用。返回本地录像是否完整。
    bool finish();

    // 录像开头有多少毫秒来自预录
    std::int64_t prerollMs() const { return preroll_ms_; }
    // 录像第一帧的采集时刻（CLOCK_MONOTONIC，微秒），还没有开始时为 -1。可以在其他线程中调用
    std::int64_t recordStartUs() const { return first_video_us_; }
    // 分段时是第一段的路径，待机时为空
    const std::string &recordPath() const { return record_path_; }
    const std::string &rtspUrl() const { return config_.rtsp_url; }
    const char *rtspStatus() const { return RtspOutput::stateName(rtsp_.state()); }
    const char *audioStatus() const;
    PacketWriter::Stats writerStats() const;
    DiskSyncer::Stats syncStats() const { return syncer_.stats(); }

private:
    bool openMp4();
    void startMuxers(bool with_audio);
    void onAudioFrame(const TimedPacket &packet);
    void onAudioEnd();

    RecordOutputConfig config_;
    std::string record_path_;
    std::unique_ptr<PacketWriter> raw_;
    std::unique_ptr<FfmpegMuxer> mp4_;
    DiskSyncer syncer_;
    RtspOutput rtsp_;
    std::mutex start_mutex_;  // 保护下面几项。画面、声音和 begin() 来自三个线程
    PrerollBuffer preroll_;
    bool waiting_ = false;
    bool muxers_started_ = false;
    std::vector<TimedPacket> early_;     // 封装启动之前的数据，从第一个关键帧开始，启动时一次写入
    std::atomic<std::int64_t> first_video_us_{-1};  // 第一个关键帧的时刻，更早的声音没有用
    std::int64_t preroll_ms_ = 0;
    std::atomic<bool> audio_ok_{false};
    std::atomic<bool> local_failed_{false};
    bool opened_ = false;
    bool finished_ = false;
    bool result_ = false;
    AudioCaptureNode audio_;  // 放在最后：它的线程会用到上面的成员，必须最先析构
};

}  // namespace nodes

#endif
