#include "nodes/AudioCaptureNode.hpp"

#include "nodes/AdtsSplitter.hpp"
#include "nodes/AudioClock.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <utility>
#include <vector>

namespace nodes {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kDrainTimeoutMs = 3000;

}  // namespace

AudioCaptureNode::~AudioCaptureNode()
{
    stop();
}

bool AudioCaptureNode::start(const AudioCaptureConfig &config, FrameCallback on_frame, EndCallback on_end)
{
    UniqueFd pcm_read;
    UniqueFd pcm_write;
    UniqueFd aac_write;

    if (thread_.joinable()) {
        errno = EINVAL;
        return false;
    }
    if (!createPipe(pcm_read, pcm_write) || !createPipe(aac_, aac_write)) {
        std::perror("audio: pipe");
        return false;
    }

    const std::string rate = std::to_string(config.sample_rate);
    const std::string channels = std::to_string(config.channels);
    // 不指定录音时长，由 stop() 结束，音频不会比视频先停
    const std::vector<std::string> record_args = {
        "arecord", "-q", "-D", config.device,
        "--buffer-time=" + std::to_string(config.buffer_time_us),
        "--period-time=" + std::to_string(config.period_time_us),
        "--avail-min=" + std::to_string(config.avail_min_us),
        "-f", "S16_LE", "-r", rate, "-c", channels, "-t", "raw"};
    // -probesize 32：格式已经指定，不需要探测。默认会先攒约 2 秒声音，而录像要等第一帧音频才开始
    // -flush_packets 1：每帧立即写出，否则低码率音频会在 ffmpeg 内部攒几秒
    const std::vector<std::string> encode_args = {
        config.ffmpeg, "-hide_banner", "-loglevel", "error", "-probesize", "32", "-f", "s16le", "-ar", rate, "-ac", channels,
        "-i", "pipe:0", "-c:a", "aac", "-b:a", config.bitrate, "-flush_packets", "1", "-f", "adts", "pipe:1"};

    if (!encoder_.start(encode_args, {{pcm_read.get(), 0}, {aac_write.get(), 1}})) {
        std::fprintf(stderr, "audio: cannot start %s: %s\n", config.ffmpeg.c_str(), std::strerror(errno));
        return false;
    }
    if (!recorder_.start(record_args, {{pcm_write.get(), 1}})) {
        std::fprintf(stderr, "audio: cannot start arecord: %s\n", std::strerror(errno));
        encoder_.terminate();
        return false;
    }

    config_ = config;
    on_frame_ = std::move(on_frame);
    on_end_ = std::move(on_end);
    stopping_ = false;
    failed_ = false;
    thread_ = std::thread(&AudioCaptureNode::run, this);
    return true;
}

void AudioCaptureNode::stop()
{
    stopping_ = true;
    if (thread_.joinable()) {
        thread_.join();
    }
}

void AudioCaptureNode::run()
{
    AdtsSplitter splitter;
    AudioClock clock(config_.sample_rate, std::int64_t{config_.offset_ms} * 1000);
    std::array<std::uint8_t, 4096> buffer;
    Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(config_.idle_timeout_ms);
    bool draining = false;

    for (;;) {
        if (stopping_ && !draining) {
            // arecord 收到 SIGINT 后退出，ffmpeg 随之读到 EOF，编码完剩余数据再退出
            recorder_.sendSignal(SIGINT);
            draining = true;
            deadline = Clock::now() + std::chrono::milliseconds(kDrainTimeoutMs);
        }
        if (Clock::now() >= deadline) {
            std::fprintf(stderr, "audio: %s\n", draining ? "encoder did not finish in time" : "no data from microphone");
            failed_ = !draining;
            break;
        }

        struct pollfd pfd = {aac_.get(), POLLIN, 0};
        if (::poll(&pfd, 1, 50) <= 0) {
            continue;
        }
        const ssize_t count = ::read(aac_.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            if (!draining && !stopping_) {
                std::fprintf(stderr, "audio: capture ended unexpectedly\n");
                failed_ = true;
            }
            break;
        }
        if (!draining) {
            deadline = Clock::now() + std::chrono::milliseconds(config_.idle_timeout_ms);
        }
        const std::int64_t now_us =
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        splitter.feed(buffer.data(), static_cast<std::size_t>(count), [&](const std::uint8_t *data, std::size_t size) {
            TimedPacket packet;
            packet.data = std::make_shared<const std::vector<std::uint8_t>>(data, data + size);
            packet.time_us = clock.stamp(now_us, !draining);
            packet.audio = true;
            on_frame_(packet);
        });
    }

    aac_.reset();
    recorder_.terminate();
    encoder_.terminate();
    on_end_();
}

}  // namespace nodes
