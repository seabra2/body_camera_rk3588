#include "nodes/FfmpegMuxer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

namespace nodes {

namespace {

constexpr int kInputFd = 3;
// 普通 MP4 正常结束时才写索引，中途断电整个文件都打不开。
// 这里在每个关键帧处写一次索引，中断时只丢最后一小段。
const char *const kFragmentFlags = "+frag_keyframe+empty_moov+default_base_moof";

// ffmpeg 按时间顺序写画面和声音，一路没有数据时会等它。麦克风中途失灵后不会再有声音，
// 所以最多等 1 秒，否则画面会一直留在 ffmpeg 的内存里，断电时丢失更多。
const char *const kMaxInterleaveUs = "1000000";

}  // namespace

FfmpegMuxer::FfmpegMuxer(std::size_t max_queued_bytes) : writer_(max_queued_bytes) {}

FfmpegMuxer::~FfmpegMuxer()
{
    abort();
}

std::vector<std::string> FfmpegMuxer::buildArgs(const FfmpegMuxerConfig &config)
{
    std::vector<std::string> args = {config.tool, "-hide_banner", "-loglevel", "error", "-y"};
    const auto add = [&args](std::initializer_list<std::string> more) { args.insert(args.end(), more); };

    // ffmpeg 默认先分析约 5 秒输入才开始输出。本地录像限制为 0.1 秒，因为这期间磁盘上还没有文件，
    // 中断会丢掉整个开头；这要求声音紧跟在第一帧画面后面送来（见 RecordOutput::startMuxers）。
    // 推流时声音比画面晚到零点几秒，限制为 1 秒。
    add({"-analyzeduration", config.rtsp ? "1000000" : "100000"});
    add({"-f", "mpegts", "-i", "pipe:" + std::to_string(kInputFd), "-map", "0:v:0"});
    if (config.audio) {
        add({"-map", "0:a:0"});
    }
    add({"-c", "copy"});
    if (config.rtsp && config.audio) {
        // 送来的 AAC（ADTS）没有全局参数，RTSP 无法在 SDP 里描述它，只能重新编码。
        // 编码器按采样数计时，aresample 负责补上中断的部分并修正时钟误差
        add({"-c:a", "aac", "-b:a", config.audio_bitrate, "-af", "aresample=async=1000"});
    } else if (config.audio) {
        add({"-bsf:a", "aac_adtstoasc"});  // 分片 MP4 要求明确指定，否则 ffmpeg 报 "Malformed AAC bitstream"
    }
    add({"-max_interleave_delta", kMaxInterleaveUs});
    add({"-muxdelay", "0", "-muxpreload", "0"});
    if (config.rtsp) {
        add({"-rtsp_transport", "tcp", "-f", "rtsp"});
    } else if (config.segment_seconds > 0U) {
        add({"-f", "segment", "-segment_time", std::to_string(config.segment_seconds), "-reset_timestamps", "1"});
        add({"-segment_format", "mp4", "-segment_format_options",
             std::string("movflags=") + kFragmentFlags + ":max_interleave_delta=" + kMaxInterleaveUs});
        if (!config.segment_list.empty()) {
            add({"-segment_list", config.segment_list, "-segment_list_type", "csv"});
        }
    } else {
        add({"-movflags", kFragmentFlags});
    }
    args.push_back(config.output);
    return args;
}

bool FfmpegMuxer::start(const FfmpegMuxerConfig &config)
{
    UniqueFd read_end;
    UniqueFd write_end;

    if (!createPipe(read_end, write_end)) {
        std::perror("ffmpeg muxer: pipe");
        return false;
    }
    if (!process_.start(buildArgs(config), {{read_end.get(), kInputFd}})) {
        std::fprintf(stderr, "ffmpeg muxer: cannot start %s: %s\n", config.tool.c_str(), std::strerror(errno));
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    packer_ = std::make_unique<TsWriter>(config.codec, config.audio);
    audio_ = config.audio;
    return writer_.start(std::move(write_end));
}

bool FfmpegMuxer::write(const TimedPacket &packet, int timeout_ms)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!packer_) {
        errno = EINVAL;
        return false;
    }
    if (start_us_ < 0 && packet.keyframe) {
        start_us_ = packet.time_us;
    }
    if (start_us_ < 0 || packet.time_us < start_us_ || (packet.audio && !audio_)) {
        return true;
    }
    const std::int64_t time_us = packet.time_us - start_us_;
    TsWriter::Bytes bytes = packet.audio ? packer_->audio(packet.data->data(), packet.data->size(), time_us)
                                         : packer_->video(packet.data->data(), packet.data->size(), packet.keyframe, time_us);
    return writer_.push(std::make_shared<const TsWriter::Bytes>(std::move(bytes)), timeout_ms);
}

bool FfmpegMuxer::finish(int timeout_ms)
{
    writer_.requestFinish();
    if (!process_.wait(timeout_ms)) {
        abort();
        return false;
    }
    const bool written = writer_.finish();
    if (!process_.succeeded()) {
        std::fprintf(stderr, "ffmpeg muxer: ffmpeg exited with code %d\n", process_.exitCode());
    }
    return written && process_.succeeded();
}

void FfmpegMuxer::abort()
{
    writer_.abort();
    process_.terminate();
}

}  // namespace nodes
