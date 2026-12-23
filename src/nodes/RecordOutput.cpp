#include "nodes/RecordOutput.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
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
// 预录最多占用的内存。要小于上面的队列，开始录像时才能一次放进去
constexpr std::size_t kPrerollBytes = kRecordQueueBytes / 2U;
// 推流队列只留约 3 秒数据，积压更多说明网络跟不上，继续排队只会增加延迟
constexpr std::size_t kRtspQueueSeconds = 3U;
constexpr std::size_t kRtspMinQueueBytes = 1024U * 1024U;

bool createParentDir(const std::string &path)
{
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos || slash == 0U || utils_mkdir_p(path.substr(0, slash).c_str()) == 0;
}

// 去掉结尾的 .mp4
std::string stemOf(const std::string &mp4_path)
{
    const std::string suffix = ".mp4";
    std::size_t stem = mp4_path.size();
    if (stem >= suffix.size() && mp4_path.compare(stem - suffix.size(), suffix.size(), suffix) == 0) {
        stem -= suffix.size();
    }
    return mp4_path.substr(0, stem);
}

// a.mp4 -> a_part<number>.mp4。record_app_status.py 和运行脚本按这个规则查找分段
std::string segmentPath(const std::string &mp4_path, const std::string &number)
{
    return stemOf(mp4_path) + "_part" + number + ".mp4";
}

// 分段起止时间，scripts/find_plate.py 用它把录像中的时刻换算成文件和秒数
std::string segmentListPath(const std::string &mp4_path)
{
    return stemOf(mp4_path) + "_segments.csv";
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
    const bool no_file = config.raw_path.empty() && config.mp4_path.empty();
    if (opened_ || no_file != (config.preroll_seconds > 0U)) {
        errno = EINVAL;
        return false;
    }
    config_ = config;
    record_path_ = config.raw_path;
    if (config.preroll_seconds > 0U) {
        preroll_ = PrerollBuffer(std::int64_t{config.preroll_seconds} * 1000000, kPrerollBytes);
        waiting_ = true;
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
    if (!config.mp4_path.empty() && !openMp4()) {
        return false;
    }

    opened_ = true;
    if (config.audio_enabled) {
        // 等到第一帧音频真正到达才启动封装（见 onAudioFrame）。麦克风不可用时改为只录视频，
        // 否则 ffmpeg 不知道声音的参数，连视频也得不到。这期间的视频留在内存里，不会丢。
        audio_ok_ = true;  // 先置位：音频线程启动后可能立刻因出错把它清掉
        if (audio_.start(
                config.audio,
                [this](const TimedPacket &packet) { onAudioFrame(packet); },
                [this]() { onAudioEnd(); })) {
            return true;
        }
        audio_ok_ = false;
        std::fprintf(stderr, "record_app: microphone unavailable, recording video only\n");
    }
    if (!waiting_) {
        startMuxers(false);
    }
    return !local_failed_;
}

bool RecordOutput::openMp4()
{
    const std::string &path = config_.mp4_path;
    if (!createParentDir(path)) {
        std::fprintf(stderr, "record_app: cannot create directory for %s: %s\n", path.c_str(), std::strerror(errno));
        return false;
    }
    record_path_ = config_.segment_seconds > 0U ? segmentPath(path, 0U) : path;
    // 同名的旧分段要先删掉，否则会被当成这次录的
    for (unsigned i = 0; config_.segment_seconds > 0U && ::unlink(segmentPath(path, i).c_str()) == 0; ++i) {
    }
    ::unlink(segmentListPath(path).c_str());
    mp4_ = std::make_unique<FfmpegMuxer>(kRecordQueueBytes);
    return true;
}

bool RecordOutput::begin(const std::string &mp4_path)
{
    std::lock_guard<std::mutex> lock(start_mutex_);
    if (!waiting_ || finished_ || mp4_path.empty()) {
        errno = EINVAL;
        return false;
    }
    config_.mp4_path = mp4_path;
    if (!openMp4()) {
        local_failed_ = true;
        return false;
    }

    waiting_ = false;
    early_ = preroll_.take();
    if (!early_.empty()) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        first_video_us_ = early_.front().time_us;
        preroll_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(now).count() - first_video_us_ / 1000;
    }
    const bool has_audio = std::any_of(early_.begin(), early_.end(), [](const TimedPacket &packet) { return packet.audio; });
    if (has_audio || !audio_ok_) {
        startMuxers(has_audio);
    }  // 麦克风还没有送来声音时，和普通录像一样等第一帧音频
    return !local_failed_;
}

void RecordOutput::startMuxers(bool with_audio)
{
    FfmpegMuxerConfig muxer;
    muxer.tool = config_.ffmpeg;
    muxer.codec = config_.codec;
    muxer.audio = with_audio;

    muxers_started_ = true;
    if (mp4_) {
        muxer.segment_seconds = config_.segment_seconds;
        muxer.output = config_.segment_seconds > 0U ? segmentPattern(config_.mp4_path) : config_.mp4_path;
        muxer.segment_list = config_.segment_seconds > 0U ? segmentListPath(config_.mp4_path) : "";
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
        // 第一帧声音放到第一帧画面后面，ffmpeg 才能马上知道声音的参数，开始写文件
        const auto audio = std::find_if(early_.begin(), early_.end(), [](const TimedPacket &packet) { return packet.audio; });
        if (audio != early_.end()) {
            std::rotate(early_.begin() + 1, audio, audio + 1);
        }
        for (const TimedPacket &packet : early_) {
            if (!local_failed_ && !mp4_->write(packet, kRecordPushTimeoutMs)) {
                local_failed_ = true;
            }
        }
        early_ = {};
    }
    if (!config_.rtsp_url.empty()) {
        muxer.output = config_.rtsp_url;
        muxer.audio = with_audio && audio_ok_;
        rtsp_.start(muxer,
                    std::max(kRtspMinQueueBytes, kRtspQueueSeconds * (config_.bitrate / 8U)),
                    config_.rtsp_retry_ms);
    }
}

void RecordOutput::onAudioFrame(const TimedPacket &packet)
{
    {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (waiting_) {
            preroll_.add(packet);
            return;
        }
        if (first_video_us_ < 0 || packet.time_us < first_video_us_) {
            return;
        }
        if (!muxers_started_) {
            early_.push_back(packet);
            startMuxers(true);
            return;
        }
    }
    if (mp4_) {
        mp4_->write(packet, kRecordPushTimeoutMs);
    }
    rtsp_.write(packet);
}

void RecordOutput::onAudioEnd()
{
    if (audio_.failed()) {
        audio_ok_ = false;
        std::fprintf(stderr, "record_app: microphone failed, recording continues without audio\n");
    }
    {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (waiting_) {
            return;
        }
        if (!muxers_started_) {
            startMuxers(false);
            return;
        }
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
    TimedPacket timed;
    timed.data = std::make_shared<const std::vector<std::uint8_t>>(data, data + packet.size);
    timed.time_us = packet.time_us;
    timed.keyframe = packet.keyframe;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (waiting_) {
            preroll_.add(timed);
            return true;
        }
        if (first_video_us_ < 0 && timed.keyframe) {
            first_video_us_ = timed.time_us;
        }
        started = muxers_started_;
        if (!started && mp4_ && first_video_us_ >= 0) {
            early_.push_back(timed);
        }
    }

    if ((raw_ && !raw_->push(timed.data, kRecordPushTimeoutMs)) ||
        (started && mp4_ && !mp4_->write(timed, kRecordPushTimeoutMs))) {
        local_failed_ = true;
        return false;
    }
    rtsp_.write(timed);
    return true;
}

bool RecordOutput::finish()
{
    if (!opened_ || finished_) {
        return result_;
    }
    finished_ = true;

    audio_.stop();
    if (waiting_) {  // 一直没有开始录像，没有文件需要保存
        result_ = !local_failed_;
        return result_;
    }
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
        return mp4_->stats();
    }
    return raw_ ? raw_->stats() : PacketWriter::Stats{};
}

}  // namespace nodes
