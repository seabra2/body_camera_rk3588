#include "nodes/FfmpegMuxer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

namespace nodes {

namespace {

constexpr int kVideoFd = 3;
constexpr int kAudioFd = 4;
constexpr std::size_t kMaxAudioBytes = 1024U * 1024U;

}  // namespace

FfmpegMuxer::FfmpegMuxer(std::size_t max_video_bytes) : video_(max_video_bytes), audio_(kMaxAudioBytes) {}

FfmpegMuxer::~FfmpegMuxer()
{
    abort();
}

std::vector<std::string> FfmpegMuxer::buildArgs(const FfmpegMuxerConfig &config)
{
    std::vector<std::string> args = {config.tool, "-hide_banner", "-loglevel", "error", "-y"};
    const auto add = [&args](std::initializer_list<std::string> more) { args.insert(args.end(), more); };

    // 推流时 ffmpeg 内部只留少量缓冲，服务器卡住才能很快反映到我们自己的队列上。
    // 它默认先分析约 5 秒输入才去连接服务器，这里限制为 1 秒。
    const std::vector<std::string> input_options =
        config.rtsp ? std::vector<std::string>{"-thread_queue_size", "64", "-analyzeduration", "1000000"}
                    : std::vector<std::string>{"-thread_queue_size", "1024"};

    // 裸码流里没有时间戳，由 -r 按固定帧率生成
    args.insert(args.end(), input_options.begin(), input_options.end());
    add({"-fflags", "+genpts", "-r", std::to_string(config.fps ? config.fps : 30U)});
    add({"-f", config.codec == media::VideoCodec::H265 ? "hevc" : "h264", "-i", "pipe:" + std::to_string(kVideoFd)});
    if (config.audio) {
        args.insert(args.end(), input_options.begin(), input_options.end());
        add({"-f", "aac", "-i", "pipe:" + std::to_string(kAudioFd)});
    }
    add({"-map", "0:v:0"});
    if (config.audio) {
        add({"-map", "1:a:0"});
    }
    add({"-c", "copy"});
    if (config.rtsp && config.audio) {
        // 管道送来的 AAC（ADTS）没有全局参数，RTSP 无法在 SDP 里描述它，只能重新编码
        add({"-c:a", "aac", "-b:a", config.audio_bitrate});
    }
    add({"-muxdelay", "0", "-muxpreload", "0"});
    if (config.rtsp) {
        add({"-rtsp_transport", "tcp", "-f", "rtsp"});
    } else {
        add({"-movflags", "+faststart"});
    }
    args.push_back(config.output);
    return args;
}

bool FfmpegMuxer::start(const FfmpegMuxerConfig &config)
{
    UniqueFd video_read;
    UniqueFd video_write;
    UniqueFd audio_read;
    UniqueFd audio_write;

    if (!createPipe(video_read, video_write) || (config.audio && !createPipe(audio_read, audio_write))) {
        std::perror("ffmpeg muxer: pipe");
        return false;
    }
    std::vector<FdMapping> fds = {{video_read.get(), kVideoFd}};
    if (config.audio) {
        fds.push_back({audio_read.get(), kAudioFd});
    }
    if (!process_.start(buildArgs(config), fds)) {
        std::fprintf(stderr, "ffmpeg muxer: cannot start %s: %s\n", config.tool.c_str(), std::strerror(errno));
        return false;
    }
    started_ = true;
    return video_.start(std::move(video_write)) && (!config.audio || audio_.start(std::move(audio_write)));
}

bool FfmpegMuxer::finish(int timeout_ms)
{
    if (!started_) {
        abort();
        return false;
    }

    // 两路必须同时开始收尾：只关一路时，ffmpeg 可能停下来等另一路的数据，两边互相等待
    video_.requestFinish();
    audio_.requestFinish();
    if (!process_.wait(timeout_ms)) {
        abort();
        return false;
    }
    const bool video_ok = video_.finish();
    audio_.abort();
    if (!process_.succeeded()) {
        std::fprintf(stderr, "ffmpeg muxer: ffmpeg exited with code %d\n", process_.exitCode());
    }
    return video_ok && process_.succeeded();
}

void FfmpegMuxer::abort()
{
    video_.abort();
    audio_.abort();
    process_.terminate();
}

}  // namespace nodes
