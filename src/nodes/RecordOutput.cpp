#include "nodes/RecordOutput.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

extern "C" {
#include "utils.h"
}

namespace nodes {

namespace {

// 本地录像队列。4K30 按 20 Mbps 计算约能缓冲 25 秒，足以吸收存储卡的短时停顿。
constexpr std::size_t kRecordQueueBytes = 64U * 1024U * 1024U;
// 队列满后，编码线程最多再等这么久
constexpr int kRecordPushTimeoutMs = 15000;
// 推流队列只留约 3 秒数据，积压更多说明网络跟不上，继续排队只会增加延迟
constexpr std::size_t kRtspQueueSeconds = 3U;
constexpr std::size_t kRtspMinQueueBytes = 1024U * 1024U;

bool createParentDir(const std::string &path)
{
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos || slash == 0U || utils_mkdir_p(path.substr(0, slash).c_str()) == 0;
}

// a.mp4 -> a_part<number>.mp4。record_app_status.py 和运行脚本按这个规则查找分段
std::string segmentPath(const std::string &mp4_path, const std::string &number)
{
    const std::string suffix = ".mp4";
    std::size_t stem = mp4_path.size();
    if (stem >= suffix.size() && mp4_path.compare(stem - suffix.size(), suffix.size(), suffix) == 0) {
        stem -= suffix.size();
    }
    return mp4_path.substr(0, stem) + "_part" + number + suffix;
}

std::string segmentPath(const std::string &mp4_path, unsigned index)
{
    char number[16];
    std::snprintf(number, sizeof(number), "%03u", index);
    return segmentPath(mp4_path, number);
}

// 给 ffmpeg 的分段文件名，编号由它填写。路径中原有的 % 要写成 %%
std::string segmentPattern(const std::string &mp4_path)
{
    std::string escaped;
    for (const char ch : mp4_path) {
        escaped += ch;
        if (ch == '%') {
            escaped += ch;
        }
    }
    return segmentPath(escaped, "%03d");
}

}  // namespace

RecordOutput::~RecordOutput()
{
    if (opened_) {
        audio_.stop();
    }
}

bool RecordOutput::open(const RecordOutputConfig &config)
{
    if (opened_ || (config.raw_path.empty() && config.mp4_path.empty())) {
        errno = EINVAL;
        return false;
    }
    config_ = config;
    if (config.mp4_path.empty()) {
        record_path_ = config.raw_path;
    } else {
        record_path_ = config.segment_seconds > 0U ? segmentPath(config.mp4_path, 0U) : config.mp4_path;
    }

    if (!config.raw_path.empty()) {
        UniqueFd fd;
        if (createParentDir(config.raw_path)) {
            fd.reset(::open(config.raw_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
        }
        if (!fd.valid()) {
            std::fprintf(stderr, "record_app: cannot create %s: %s\n", config.raw_path.c_str(), std::strerror(errno));
            return false;
        }
        raw_ = std::make_unique<PacketWriter>(kRecordQueueBytes);
        if (!raw_->start(std::move(fd))) {
            return false;
        }
    }
    if (!config.mp4_path.empty()) {
        if (!createParentDir(config.mp4_path)) {
            std::fprintf(stderr, "record_app: cannot create directory for %s: %s\n", config.mp4_path.c_str(), std::strerror(errno));
            return false;
        }
        // 同名的旧分段要先删掉，否则会被当成这次录的
        for (unsigned i = 0; config.segment_seconds > 0U && ::unlink(segmentPath(config.mp4_path, i).c_str()) == 0; ++i) {
        }
        mp4_ = std::make_unique<FfmpegMuxer>(kRecordQueueBytes);
    }

    opened_ = true;
    if (config.audio_enabled) {
        // 等到第一帧音频真正到达才启动封装（见 onAudioFrame）。麦克风不可用时改为只录视频，
        // 否则 ffmpeg 会一直等音频，最后连视频也得不到。这期间的视频留在队列里，不会丢。
        audio_ok_ = true;  // 先置位：音频线程启动后可能立刻因出错把它清掉
        if (audio_.start(
                config.audio,
                [this](const PacketBuffer &packet) { onAudioFrame(packet); },
                [this]() { onAudioEnd(); })) {
            return true;
        }
        audio_ok_ = false;
        std::fprintf(stderr, "record_app: microphone unavailable, recording video only\n");
    }
    startMuxers(false);
    return !local_failed_;
}

void RecordOutput::startMuxers(bool with_audio)
{
    FfmpegMuxerConfig muxer;
    muxer.tool = config_.ffmpeg;
    muxer.codec = config_.codec;
    muxer.fps = config_.fps;
    muxer.audio = with_audio;

    muxers_started_ = true;
    if (mp4_) {
        muxer.segment_seconds = config_.segment_seconds;
        muxer.output = config_.segment_seconds > 0U ? segmentPattern(config_.mp4_path) : config_.mp4_path;
        if (!mp4_->start(muxer)) {
            local_failed_ = true;
        }
        muxer.segment_seconds = 0;
        const auto path_of = [this](unsigned index) -> std::string {
            if (config_.segment_seconds > 0U) {
                return segmentPath(config_.mp4_path, index);
            }
            return index == 0U ? config_.mp4_path : "";
        };
        if (config_.sync_interval_ms > 0) {
            syncer_.start(path_of, config_.sync_interval_ms);
        } else {
            syncer_.start(path_of, 1000, [](int) { return 0; });  // 不写盘，但仍要统计段数
        }
    }
    if (!config_.rtsp_url.empty()) {
        muxer.output = config_.rtsp_url;
        rtsp_.start(muxer,
                    std::max(kRtspMinQueueBytes, kRtspQueueSeconds * (config_.bitrate / 8U)),
                    config_.rtsp_retry_ms);
    }
}

void RecordOutput::onAudioFrame(const PacketBuffer &packet)
{
    if (!muxers_started_) {
        startMuxers(true);
    }
    if (mp4_) {
        mp4_->audio().push(packet, kRecordPushTimeoutMs);
    }
    rtsp_.writeAudio(packet);
}

void RecordOutput::onAudioEnd()
{
    if (audio_.failed()) {
        audio_ok_ = false;
        std::fprintf(stderr, "record_app: microphone failed, recording continues without audio\n");
    }
    if (!muxers_started_) {
        startMuxers(false);
        return;
    }
    // 关闭音频管道，让 ffmpeg 知道不会再有音频，继续封装视频
    if (mp4_) {
        mp4_->audio().requestFinish();
    }
    rtsp_.endAudio();
}

bool RecordOutput::writeVideo(const media::EncodedVideoPacket &packet)
{
    if (!opened_ || finished_ || local_failed_) {
        errno = EIO;
        return false;
    }
    if (!packet.data || packet.size == 0U) {
        return true;
    }

    // 编码器的缓冲在回调返回后就会被复用，这里复制一次，之后各路输出共享
    const auto *data = static_cast<const std::uint8_t *>(packet.data);
    const PacketBuffer buffer = std::make_shared<const std::vector<std::uint8_t>>(data, data + packet.size);

    if ((raw_ && !raw_->push(buffer, kRecordPushTimeoutMs)) ||
        (mp4_ && !mp4_->video().push(buffer, kRecordPushTimeoutMs))) {
        local_failed_ = true;
        return false;
    }
    rtsp_.writeVideo(buffer, packet.keyframe);
    return true;
}

bool RecordOutput::finish()
{
    if (!opened_ || finished_) {
        return result_;
    }
    finished_ = true;

    audio_.stop();
    const bool raw_ok = !raw_ || raw_->finish();
    const bool mp4_ok = !mp4_ || mp4_->finish(-1);
    const bool synced = syncer_.finish();  // 写盘出错说明磁盘上的数据可能不完整
    // 推流放在最后，不让它推迟录像文件落盘
    rtsp_.stop();

    result_ = raw_ok && mp4_ok && synced && !local_failed_;
    if (!config_.rtsp_url.empty()) {
        std::printf("record_app: rtsp_summary reconnects=%llu\n", static_cast<unsigned long long>(rtsp_.reconnects()));
    }
    return result_;
}

const char *RecordOutput::audioStatus() const
{
    return !config_.audio_enabled ? "disabled" : (audio_ok_ ? "ok" : "unavailable");
}

PacketWriter::Stats RecordOutput::writerStats() const
{
    if (mp4_) {
        return mp4_->video().stats();
    }
    return raw_ ? raw_->stats() : PacketWriter::Stats{};
}

}  // namespace nodes
