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
// 普通 MP4 正常结束时才写索引，中途断电整个文件都打不开。
// 这里在每个关键帧处写一次索引，中断时只丢最后一小段。
const char *const kFragmentFlags = "+frag_keyframe+empty_moov+default_base_moof";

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
    // ffmpeg 默认先分析约 5 秒输入才开始输出：推流限制为 1 秒；本地录像限制为 0.1 秒，
    // 因为这期间磁盘上还没有文件，中断会丢掉整个开头。
    const std::vector<std::string> input_options =
        config.rtsp ? std::vector<std::string>{"-thread_queue_size", "64", "-analyzeduration", "1000000"}
                    : std::vector<std::string>{"-thread_queue_size", "1024", "-analyzeduration", "100000"};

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
    } else if (config.audio) {
        add({"-bsf:a", "aac_adtstoasc"});  // 分片 MP4 要求明确指定，否则 ffmpeg 报 "Malformed AAC bitstream"
    }
    add({"-muxdelay", "0", "-muxpreload", "0"});
    if (config.rtsp) {
        add({"-rtsp_transport", "tcp", "-f", "rtsp"});
    } else if (config.segment_seconds > 0U) {
        add({"-f", "segment", "-segment_time", std::to_string(config.segment_seconds), "-reset_timestamps", "1"});
        add({"-segment_format", "mp4", "-segment_format_options", std::string("movflags=") + kFragmentFlags});
    } else {
        add({"-movflags", kFragmentFlags});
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
