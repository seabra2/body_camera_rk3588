// 输出模块单元测试：用临时目录里的假 ffmpeg 和假 arecord 模拟各种故障，
// 验证推流和麦克风出问题时本地录像仍然完整。不验证真实 ffmpeg 的参数和封装结果。

#include "media/AnnexB.hpp"
#include "nodes/FfmpegMuxer.hpp"
#include "nodes/AdtsSplitter.hpp"
#include "nodes/AudioClock.hpp"
#include "nodes/PrerollBuffer.hpp"
#include "nodes/RecordOutput.hpp"
#include "ts_reader.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

int g_checks = 0;
int g_failures = 0;
std::string g_dir;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

// 最后一个参数是输出位置，由它决定假 ffmpeg 的行为
const char *const kFakeFfmpeg = R"(#!/bin/bash
out="${@: -1}"
echo "$*" >>"$FAKE_DIR/calls"
save() { cat <&3 >"$name"; }
case "$out" in
  pipe:1) exec cat ;;
  *fail.mp4) exit 1 ;;
  *.mp4) name="$out"; save "$@" ;;
  rtsp://ok) name="$FAKE_DIR/rtsp"; save "$@" ;;
  rtsp://refused) exit 1 ;;
  rtsp://rejected) head -c 3000 <&3 >/dev/null; sleep 4; exit 1 ;;
  rtsp://stalled) trap '' TERM; while :; do sleep 0.2; done ;;
  rtsp://flaky)
    if [[ ! -e "$FAKE_DIR/flaky" ]]; then touch "$FAKE_DIR/flaky"; head -c 3000 <&3 >/dev/null; exit 1; fi
    name="$FAKE_DIR/rtsp"; save "$@" ;;
esac
)";

const char *const kFakeArecord = R"(#!/bin/bash
trap 'exit 1' INT TERM
case "$FAKE_AUDIO" in
  silent) while :; do sleep 0.05; done ;;
  broken) exit 1 ;;
  dies) for i in {1..20}; do cat "$FAKE_DIR/frame"; done; exit 1 ;;
  *) while :; do cat "$FAKE_DIR/frame"; sleep 0.02; done ;;
esac
)";

void writeFile(const std::string &path, const std::string &text)
{
    std::ofstream(path, std::ios::binary) << text;
    ::chmod(path.c_str(), 0755);
}

Bytes readFile(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

bool contains(const std::string &path, const std::string &text)
{
    const Bytes data = readFile(path);
    return std::search(data.begin(), data.end(), text.begin(), text.end()) != data.end();
}

// 假 ffmpeg 保存的是送给它的 MPEG-TS，取出其中的画面和声音
TsContent readTs(const std::string &path)
{
    const TsContent content = parseTs(readFile(path));
    CHECK(content.error.empty());
    return content;
}

Bytes videoOf(const std::string &path)
{
    return TsContent::join(readTs(path).video);
}

std::int64_t nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool waitUntil(const std::function<bool()> &condition, int timeout_ms = 5000)
{
    const Clock::time_point start = Clock::now();
    while (!condition()) {
        if (msSince(start) > timeout_ms) {
            return false;
        }
        sleepMs(10);
    }
    return true;
}

Bytes adtsFrame(std::size_t size)
{
    Bytes frame(size, 0x55);
    const std::uint8_t header[7] = {0xFF, 0xF1, 0x60, static_cast<std::uint8_t>(0x40U | (size >> 11U)),
                                    static_cast<std::uint8_t>(size >> 3U), static_cast<std::uint8_t>((size & 7U) << 5U), 0xFC};
    std::copy(header, header + 7, frame.begin());
    return frame;
}

nodes::PacketBuffer packetOf(std::size_t size, std::uint8_t value)
{
    return std::make_shared<const Bytes>(size, value);
}

// 生成一段视频并送入输出，每 5 帧一个关键帧
struct Video {
    Bytes sent;
    double max_write_ms = 0.0;
    double last_ms = 0.0;  // 最后一帧和第一帧的时间差

    bool write(nodes::RecordOutput &output, int frames, std::size_t size = 1000, int interval_ms = 5)
    {
        for (int i = 0; i < frames; ++i, ++index_) {
            Bytes data(size, static_cast<std::uint8_t>(index_ % 200 + 10));
            const bool key = index_ % 5 == 0;
            const std::uint8_t head[5] = {0, 0, 0, 1, static_cast<std::uint8_t>(key ? 0x65 : 0x41)};
            std::copy(head, head + 5, data.begin());
            media::EncodedVideoPacket packet;
            packet.data = data.data();
            packet.size = data.size();
            packet.keyframe = key;
            packet.time_us = nowUs();
            first_us_ = index_ == 0 ? packet.time_us : first_us_;
            last_ms = static_cast<double>(packet.time_us - first_us_) / 1000.0;
            const Clock::time_point start = Clock::now();
            const bool ok = output.writeVideo(packet);
            max_write_ms = std::max(max_write_ms, msSince(start));
            if (!ok) {
                return false;
            }
            sent.insert(sent.end(), data.begin(), data.end());
            sleepMs(interval_ms);
        }
        return true;
    }

private:
    int index_ = 0;
    std::int64_t first_us_ = 0;
};

nodes::RecordOutputConfig makeConfig(const std::string &name, const char *rtsp = "", const char *audio = nullptr)
{
    nodes::RecordOutputConfig config;
    config.ffmpeg = g_dir + "/ffmpeg";
    config.mp4_path = g_dir + "/out/" + name + ".mp4";
    config.rtsp_url = rtsp;
    config.rtsp_retry_ms = 100;
    config.audio_enabled = audio != nullptr;
    config.audio.ffmpeg = config.ffmpeg;
    config.audio.idle_timeout_ms = 400;
    ::setenv("FAKE_AUDIO", audio ? audio : "", 1);
    std::remove((g_dir + "/calls").c_str());
    std::remove((g_dir + "/rtsp").c_str());
    return config;
}

// ---------- 基础部件 ----------

void testKeyframe()
{
    using media::isKeyframe;
    using media::VideoCodec;
    const Bytes idr = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 0, 1, 0x68, 3, 0, 0, 1, 0x65, 9};
    const Bytes inter = {0, 0, 0, 1, 0x41, 9, 0, 0, 1, 0x65, 9};
    const Bytes headers = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 0, 1, 0x68, 3};
    const Bytes hevc_idr = {0, 0, 0, 1, 0x40, 1, 0, 0, 0, 1, 0x26, 1, 9};
    const Bytes hevc_inter = {0, 0, 0, 1, 0x02, 1, 9};
    CHECK(isKeyframe(idr.data(), idr.size(), VideoCodec::H264));
    CHECK(!isKeyframe(inter.data(), inter.size(), VideoCodec::H264));
    CHECK(!isKeyframe(headers.data(), headers.size(), VideoCodec::H264));
    CHECK(isKeyframe(hevc_idr.data(), hevc_idr.size(), VideoCodec::H265));
    CHECK(!isKeyframe(hevc_inter.data(), hevc_inter.size(), VideoCodec::H265));
    CHECK(!isKeyframe(nullptr, 0, VideoCodec::H264) && !isKeyframe(idr.data(), 4, VideoCodec::H264));
}

void testAdtsSplitter()
{
    Bytes stream = {1, 2, 0xFF, 3};  // 开头混入无关数据
    for (const std::size_t size : {20U, 300U, 3000U, 7U}) {
        const Bytes frame = adtsFrame(size);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    for (const std::size_t chunk : {1U, 13U, 5000U}) {
        nodes::AdtsSplitter splitter;
        std::vector<std::size_t> sizes;
        for (std::size_t pos = 0; pos < stream.size(); pos += chunk) {
            splitter.feed(stream.data() + pos, std::min(chunk, stream.size() - pos),
                          [&sizes](const std::uint8_t *, std::size_t size) { sizes.push_back(size); });
        }
        CHECK((sizes == std::vector<std::size_t>{20, 300, 3000, 7}));
    }
}

void testProcess()
{
    nodes::ProcessNode process;
    CHECK(!process.start({"/no/such/program"}) && errno == ENOENT && !process.running());
    CHECK(process.start({"sh", "-c", "exit 7"}) && process.wait() && process.exitCode() == 7 && !process.succeeded());
    CHECK(process.start({"true"}) && process.wait() && process.succeeded());
    // 父进程忽略 SIGPIPE，子进程不应继承
    CHECK(process.start({"sh", "-c", "kill -PIPE $$; exit 0"}) && process.wait() && process.exitCode() == 128 + SIGPIPE);

    // 两个描述符互换编号，且子进程在独立的进程组中
    nodes::UniqueFd a_read, a_write, b_read, b_write;
    CHECK(nodes::createPipe(a_read, a_write) && nodes::createPipe(b_read, b_write));
    CHECK(process.start({"sh", "-c", "echo A >&" + std::to_string(b_write.get()) + "; echo B >&" + std::to_string(a_write.get())},
                        {{a_write.get(), b_write.get()}, {b_write.get(), a_write.get()}}));
    CHECK(process.wait() && process.succeeded());
    char text[3] = {};
    CHECK(::read(a_read.get(), text, 2) == 2 && text[0] == 'A');
    CHECK(::read(b_read.get(), text, 2) == 2 && text[0] == 'B');
    CHECK(process.start({"sh", "-c", "test \"$(ps -o pgid= -p $$ | tr -d ' ')\" = $$"}) && process.wait() && process.succeeded());

    const Clock::time_point start = Clock::now();
    CHECK(process.start({"sh", "-c", "trap '' TERM; while :; do sleep 0.1; done"}));
    sleepMs(100);
    CHECK(!process.wait(50) && process.running());
    process.terminate(200);
    CHECK(!process.running() && process.exitCode() == 128 + SIGKILL && msSince(start) < 1500);
}

void testPacketWriter()
{
    nodes::UniqueFd read_end, write_end;
    {
        nodes::PacketWriter writer(1000);
        CHECK(writer.push(packetOf(10, 1), 0));  // 启动前先入队
        CHECK(nodes::createPipe(read_end, write_end) && writer.start(std::move(write_end)));
        CHECK(writer.push(packetOf(5000, 2), 1000));  // 单包超过上限也能写
        CHECK(writer.finish() && !writer.push(packetOf(1, 3), 0));
        Bytes data(6000);
        CHECK(::read(read_end.get(), data.data(), data.size()) == 5010 && data[9] == 1 && data[10] == 2);
        CHECK(::read(read_end.get(), data.data(), data.size()) == 0);  // 已关闭，读到 EOF
        CHECK(writer.stats().packets == 2 && writer.stats().bytes == 5010);
    }
    {
        // 对端不读：队列满后按要求超时，中止要立即生效
        nodes::PacketWriter writer(200000);
        CHECK(nodes::createPipe(read_end, write_end) && writer.start(std::move(write_end)));
        CHECK(writer.push(packetOf(100000, 1), 0) && writer.push(packetOf(100000, 1), 0));
        CHECK(!writer.push(packetOf(100000, 1), 0) && errno == ETIMEDOUT);
        Clock::time_point start = Clock::now();
        CHECK(!writer.push(packetOf(100000, 1), 100) && msSince(start) >= 95);
        start = Clock::now();
        writer.abort();
        CHECK(msSince(start) < 500 && !writer.finish());
    }
    {
        nodes::PacketWriter writer(200000, 200);
        CHECK(nodes::createPipe(read_end, write_end) && writer.start(std::move(write_end)));
        CHECK(writer.push(packetOf(100000, 1), 0));
        CHECK(waitUntil([&]() { return writer.failed(); }, 2000));  // 停滞超时
        CHECK(!writer.push(packetOf(1, 1), 0) && errno == EPIPE);
    }
    {
        nodes::PacketWriter writer(1000);
        CHECK(nodes::createPipe(read_end, write_end) && writer.start(std::move(write_end)));
        read_end.reset();  // 对端退出
        CHECK(writer.push(packetOf(10, 1), 0) && waitUntil([&]() { return writer.failed(); }) && !writer.finish());
    }
    nodes::PacketWriter never_started(1000);
    CHECK(never_started.push(packetOf(10, 1), 0) && !never_started.finish());
}

void testDiskSyncer()
{
    const auto path_of = [](unsigned index) { return g_dir + "/sync_" + std::to_string(index); };
    const auto inode = [](int fd) {
        struct stat info {};
        return ::fstat(fd, &info) == 0 ? info.st_ino : 0;
    };
    const auto inodeOf = [&](unsigned index) {
        struct stat info {};
        return ::stat(path_of(index).c_str(), &info) == 0 ? info.st_ino : 0;
    };
    {
        // 文件还没出现时等待；切换时旧文件要再写一次；结束时写最后一次
        std::mutex mutex;
        std::vector<ino_t> synced;
        const auto count = [&](ino_t file) {
            std::lock_guard<std::mutex> lock(mutex);
            return std::count(synced.begin(), synced.end(), file);
        };
        nodes::DiskSyncer syncer;
        syncer.start(path_of, 10, [&](int fd) {
            std::lock_guard<std::mutex> lock(mutex);
            synced.push_back(inode(fd));
            return ::fdatasync(fd);
        });
        sleepMs(50);
        CHECK(syncer.stats().syncs == 0 && syncer.stats().files == 0);
        writeFile(path_of(0), "a");
        CHECK(waitUntil([&]() { return count(inodeOf(0)) >= 3; }));
        writeFile(path_of(1), "b");
        writeFile(path_of(2), "c");  // 两次检查之间换了不止一个文件，中间的也不能漏
        CHECK(waitUntil([&]() { return count(inodeOf(2)) >= 1; }) && count(inodeOf(1)) == 1);
        const auto before = count(inodeOf(0));
        sleepMs(50);
        CHECK(count(inodeOf(0)) == before);  // 已经写完的文件不再处理
        CHECK(syncer.finish() && syncer.finish() && syncer.stats().files == 3 && syncer.stats().errors == 0);
    }
    {
        // 间隔很长时，结束前也要写一次；写盘出错要报告
        nodes::DiskSyncer syncer;
        syncer.start(path_of, 60000, [](int) {
            errno = EIO;
            return -1;
        });
        const Clock::time_point start = Clock::now();
        CHECK(!syncer.finish() && msSince(start) < 1000 && syncer.stats().errors >= 1);
    }
    nodes::DiskSyncer never_started;
    CHECK(never_started.finish());
}

void testPrerollBuffer()
{
    // 画面每 100 ms 一帧，每秒一个关键帧，内容是帧号；声音每帧 64 ms，录下后 200 ms 才到达
    const auto fill = [](nodes::PrerollBuffer &buffer, int end_ms, int first_ms = 0) {
        for (int ms = first_ms; ms < end_ms; ++ms) {
            if (ms % 100 == 0) {
                buffer.add({packetOf(10, static_cast<std::uint8_t>(ms / 100)), ms * 1000, false, ms % 1000 == 0});
            }
            if (ms >= 200 && (ms - 200) % 64 == 0) {
                buffer.add({packetOf(1, static_cast<std::uint8_t>((ms - 200) / 64)), (ms - 200) * 1000, true, false});
            }
        }
    };
    const auto check = [](const std::vector<nodes::TimedPacket> &packets, std::int64_t first_ms, std::size_t video, std::size_t audio) {
        CHECK(!packets.empty() && packets.front().keyframe && packets.front().time_us == first_ms * 1000);
        CHECK(std::is_sorted(packets.begin(), packets.end(),
                             [](const nodes::TimedPacket &a, const nodes::TimedPacket &b) { return a.time_us < b.time_us; }));
        const auto count = std::count_if(packets.begin(), packets.end(), [](const nodes::TimedPacket &packet) { return packet.audio; });
        CHECK(static_cast<std::size_t>(count) == audio && packets.size() == video + audio);
    };
    {
        nodes::PrerollBuffer buffer(2000000, 100000);
        fill(buffer, 5550);
        check(buffer.take(), 3000, 26U, 37U);  // 声音从 3008 ms 到 5312 ms
        CHECK(buffer.take().empty());
    }
    {
        // 占用内存超过上限时提前丢弃，仍然从关键帧开始
        nodes::PrerollBuffer buffer(4000000, 150);
        fill(buffer, 5450);
        check(buffer.take(), 4000, 15U, 20U);
    }
    {
        // 第一个关键帧之前的数据没有用
        nodes::PrerollBuffer buffer(2000000, 100000);
        fill(buffer, 1450, 500);
        check(buffer.take(), 1000, 5U, 4U);
    }
}

// 模拟声卡每 period_ms 送来一批声音。编码器在一帧开头之后再收到 3 帧时长的声音才送出它。
// drift_ppm 是声卡时钟的误差；lost_at_s 时丢掉 1 秒；late_at_s 时系统卡住 1.5 秒，但没有丢声音。
// 返回 [check_from_s, end_s) 中推算结果的最大误差，毫秒。
double worstClockError(std::uint32_t rate, int period_ms, double drift_ppm, double end_s, double check_from_s,
                       double lost_at_s = 1e9, double late_at_s = 1e9)
{
    nodes::AudioClock clock(rate, 0);
    const double frame_s = 1024.0 / rate;
    const double base_s = 1000.0;
    double worst = 0.0;
    std::int64_t last = 0;
    for (std::int64_t i = 0;; ++i) {
        // 采样计数对应的真实时刻
        const auto realTime = [&](double sample_s) {
            const double real = sample_s * (1.0 + drift_ppm / 1e6);
            return real >= lost_at_s ? real + 1.0 : real;
        };
        const double begin = realTime(static_cast<double>(i - 1) * frame_s);
        if (begin >= end_s) {
            return worst;
        }
        const double period = period_ms / 1000.0;
        const double ready = std::ceil(static_cast<double>(i + 2) * frame_s / period - 1e-9) * period;
        double arrival = realTime(ready);
        if (arrival >= late_at_s && arrival < late_at_s + 1.5) {
            arrival = late_at_s + 1.5;
        }
        const std::int64_t stamp = clock.stamp(static_cast<std::int64_t>((base_s + arrival) * 1e6));
        CHECK(stamp > last);
        last = stamp;
        if (begin >= check_from_s) {
            worst = std::max(worst, std::fabs(static_cast<double>(stamp) / 1000.0 - (base_s + begin) * 1000.0));
        }
    }
}

void testAudioClock()
{
    CHECK(worstClockError(16000, 250, 0.0, 60.0, 5.0) < 10.0);
    CHECK(worstClockError(48000, 250, 0.0, 60.0, 5.0) < 10.0);
    CHECK(worstClockError(44100, 125, 0.0, 60.0, 5.0) < 10.0);
    CHECK(worstClockError(16000, 250, 0.0, 60.0, 0.0) < 130.0);  // 刚开始只有一批数据，误差较大
    // 声卡快或慢万分之二，录 1 小时：不校正时会差 720 ms
    CHECK(worstClockError(16000, 250, 200.0, 3600.0, 5.0) < 10.0);
    CHECK(worstClockError(16000, 250, -200.0, 3600.0, 5.0) < 10.0);
    // 丢失声音约 1 秒后改正；系统暂时卡住时不能误判
    CHECK(worstClockError(16000, 250, 0.0, 30.0, 17.0, 10.0) < 10.0);
    CHECK(worstClockError(16000, 250, 0.0, 30.0, 11.5, 10.0) < 130.0);
    CHECK(worstClockError(16000, 250, 0.0, 30.0, 5.0, 1e9, 10.0) < 10.0);

    // 停止时编码器提前送出剩余的帧，不能因此改变时间
    nodes::AudioClock clock(16000, 40000);
    std::int64_t last = 0;
    for (int i = 0; i < 100; ++i) {
        last = clock.stamp(1000000 + i * 64000);
    }
    CHECK(last == 1000000 + 99 * 64000 - 3 * 64000 + 40000);
    CHECK(clock.stamp(1000000 + 99 * 64000, false) == last + 64000);
}

// ---------- 整体行为 ----------

void testMuxerArgs()
{
    const auto args = [](bool rtsp, bool audio, std::uint32_t segment_seconds = 0) {
        nodes::FfmpegMuxerConfig config;
        config.rtsp = rtsp;
        config.audio = audio;
        config.segment_seconds = segment_seconds;
        std::string text;
        for (const std::string &arg : nodes::FfmpegMuxer::buildArgs(config)) {
            text += arg + " ";
        }
        return text;
    };
    const auto has = [](const std::string &text, const char *part) { return text.find(part) != std::string::npos; };

    // 推流必须重新编码音频，否则 ffmpeg 报 "AAC with no global headers"；本地录像不重新编码
    CHECK(has(args(true, true), "-c copy -c:a aac ") && has(args(true, true), "aresample=async"));
    CHECK(!has(args(true, false), "-c:a") && !has(args(true, false), "0:a:0"));
    CHECK(has(args(false, true), "-bsf:a aac_adtstoasc ") && !has(args(true, true), "-bsf:a"));
    CHECK(!has(args(false, false), "-bsf:a"));
    CHECK(!has(args(false, true), "-c:a") && !has(args(false, true), "aresample"));

    // 不分段时也要分片，中断后才能播放。推流不受分段影响
    CHECK(has(args(false, true), "-movflags +frag_keyframe+empty_moov") && !has(args(false, true), "-f segment"));
    CHECK(has(args(false, true, 60), "-f segment -segment_time 60 "));
    CHECK(has(args(false, true, 60), "-segment_format_options movflags=+frag_keyframe+empty_moov+default_base_moof:max_interleave_delta="));
    CHECK(!has(args(true, true, 60), "segment") && !has(args(true, true), "movflags"));
}

void testEverythingWorks()
{
    nodes::RecordOutputConfig config = makeConfig("normal", "rtsp://ok", "ok");
    config.raw_path = g_dir + "/out/normal.h264";
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config) && output.recordPath() == config.mp4_path);
    CHECK(video.write(output, 60, 1000, 60));
    CHECK(std::string(output.rtspStatus()) == "streaming" && std::string(output.audioStatus()) == "ok");
    CHECK(output.finish() && output.finish());
    CHECK(!output.writeVideo({}));
    CHECK(readFile(config.raw_path) == video.sent);
    CHECK(output.writerStats().bytes == readFile(config.mp4_path).size());
    CHECK(output.syncStats().syncs >= 3 && output.syncStats().files == 1 && output.syncStats().errors == 0);

    const TsContent saved = readTs(config.mp4_path);
    CHECK(TsContent::join(saved.video) == video.sent && saved.video.size() == 60U && saved.audio.size() >= 20U);
    CHECK(!saved.audio.empty() && saved.audio[0].data.size() == 40U && saved.audio[0].data[0] == 0xFF);
    CHECK(!saved.audio.empty() && saved.audio[0].seconds >= saved.video[0].seconds);
    // 时间来自采集时刻，不是固定的 30 帧/秒
    CHECK(!saved.video.empty() && std::fabs((saved.video.back().seconds - saved.video[0].seconds) * 1000.0 - video.last_ms) < 1.0);
    // 推流从某个关键帧开始，之后与录像一致
    const Bytes rtsp = videoOf(g_dir + "/rtsp");
    CHECK(rtsp.size() > 5000 && rtsp[4] == 0x65);
    CHECK(rtsp.size() <= video.sent.size() && std::equal(rtsp.rbegin(), rtsp.rend(), video.sent.rbegin()));
    CHECK(contains(g_dir + "/calls", "-f mpegts") && contains(g_dir + "/calls", "-rtsp_transport tcp"));
}

// 假 ffmpeg 不会分段，这里只检查文件名和推流参数。真实的分段见 test_segment_recording
void testSegmentNames()
{
    nodes::RecordOutputConfig config = makeConfig("50%d", "rtsp://ok");
    config.segment_seconds = 60;
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config) && output.recordPath() == g_dir + "/out/50%d_part000.mp4");
    CHECK(video.write(output, 30, 1000, 10) && output.finish());
    CHECK(contains(g_dir + "/calls", "-reset_timestamps 1") && contains(g_dir + "/calls", "/out/50%%d_part%03d.mp4"));
    CHECK(contains(g_dir + "/calls", "-f rtsp rtsp://ok"));

    // 同名的旧分段要清掉，否则会被当成这次录的
    config = makeConfig("again");
    config.segment_seconds = 60;
    const std::string stem = g_dir + "/out/again_part00";
    writeFile(stem + "0.mp4", "old");
    writeFile(stem + "1.mp4", "old");
    nodes::RecordOutput again;
    CHECK(again.open(config) && again.finish());
    CHECK(::access((stem + "0.mp4").c_str(), F_OK) != 0 && ::access((stem + "1.mp4").c_str(), F_OK) != 0);
}

// 待机时不写任何文件；开始后，预录的部分和后面的画面连在一起
void testPreroll()
{
    nodes::RecordOutputConfig config = makeConfig("preroll", "rtsp://ok", "ok");
    const std::string path = config.mp4_path;
    config.preroll_seconds = 1;
    config.audio.sample_rate = 48000;  // 每帧约 21 ms，与假麦克风的速度接近
    {
        nodes::RecordOutput output;
        CHECK(!output.open(config));  // 待机时还不知道录到哪里
    }
    config.mp4_path.clear();
    {
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(config) && video.write(output, 150, 1000, 10));
        CHECK(output.recordPath().empty() && ::access(path.c_str(), F_OK) != 0 && !contains(g_dir + "/calls", "pipe:3"));
        const std::size_t before = video.sent.size();
        CHECK(output.begin(path) && !output.begin(path) && output.recordPath() == path);
        CHECK(output.prerollMs() >= 1000 && output.prerollMs() < 1300);
        CHECK(video.write(output, 30, 1000, 10) && output.finish());
        const TsContent content = readTs(path);
        const Bytes saved = TsContent::join(content.video);
        CHECK(saved.size() > video.sent.size() - before + 50000U && saved.size() < video.sent.size());
        CHECK(saved.size() > 4U && saved[4] == 0x65);  // 从关键帧开始
        CHECK(saved.size() <= video.sent.size() && std::equal(saved.rbegin(), saved.rend(), video.sent.rbegin()));
        CHECK(content.audio.size() >= 20U);
    }
    // 麦克风不可用时只录画面
    for (const char *audio : {"broken", "silent"}) {
        config.mp4_path = path;
        config = makeConfig(std::string("preroll_") + audio, "", audio);
        const std::string target = config.mp4_path;
        config.mp4_path.clear();
        config.preroll_seconds = 1;
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(config) && video.write(output, 60, 1000, 10));
        CHECK(output.begin(target) && video.write(output, 20, 1000, 5) && output.finish());
        const TsContent saved = readTs(target);
        CHECK(TsContent::join(saved.video) == video.sent && saved.audio_type == 0);
    }
    {
        // 一直没有开始：没有文件，也不算失败
        config = makeConfig("never", "", "ok");
        config.mp4_path.clear();
        config.preroll_seconds = 1;
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(config) && video.write(output, 20) && output.finish() && !output.begin(path));
    }
    {
        nodes::RecordOutput output;
        Video video;
        config.audio_enabled = false;
        CHECK(output.open(config) && video.write(output, 5));
        CHECK(!output.begin("/proc/no_such_folder/a.mp4") && !video.write(output, 1) && !output.finish());
    }
}

void testRtspStalled()
{
    const nodes::RecordOutputConfig config = makeConfig("stalled", "rtsp://stalled");
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config));
    CHECK(video.write(output, 150, 50000, 10));  // 共 7.5 MB，远超推流队列
    CHECK(video.max_write_ms < 200.0);
    CHECK(std::string(output.rtspStatus()) == "reconnecting");
    const Clock::time_point start = Clock::now();
    CHECK(output.finish() && msSince(start) < 6000);
    CHECK(videoOf(config.mp4_path) == video.sent);
}

void testRtspRefusedOrMissing()
{
    const nodes::RecordOutputConfig config = makeConfig("refused", "rtsp://refused");
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config) && video.write(output, 100));
    CHECK(output.finish() && videoOf(config.mp4_path) == video.sent);
    CHECK(std::string(output.rtspStatus()) == "disabled");
}

// 服务器过了几秒才拒绝（例如密码错误）：这期间 ffmpeg 一直在，但不再读数据，不能显示正在推流
void testRtspRejectedLate()
{
    const nodes::RecordOutputConfig config = makeConfig("rejected", "rtsp://rejected");
    nodes::RecordOutput output;
    Video video;
    bool streaming = false;
    CHECK(output.open(config));
    for (int i = 0; i < 39; ++i) {
        CHECK(video.write(output, 5, 1000, 20));
        streaming = streaming || std::string(output.rtspStatus()) == "streaming";
    }
    CHECK(!streaming);
    CHECK(output.finish() && videoOf(config.mp4_path) == video.sent);
}

void testRtspReconnects()
{
    const nodes::RecordOutputConfig config = makeConfig("flaky", "rtsp://flaky");
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config));
    CHECK(video.write(output, 200, 1000, 10));
    CHECK(output.finish() && videoOf(config.mp4_path) == video.sent);
    const Bytes rtsp = videoOf(g_dir + "/rtsp");
    CHECK(rtsp.size() > 10000 && rtsp.size() < video.sent.size() && rtsp[4] == 0x65);
    CHECK(!rtsp.empty() && std::equal(rtsp.rbegin(), rtsp.rend(), video.sent.rbegin()));
}

void testMicrophoneProblems()
{
    for (const char *mode : {"silent", "broken", "dies"}) {
        const nodes::RecordOutputConfig config = makeConfig(std::string("mic_") + mode, "rtsp://ok", mode);
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(config) && video.write(output, 100, 1000, 10));
        CHECK(std::string(output.audioStatus()) == "unavailable");
        CHECK(output.finish() && videoOf(config.mp4_path) == video.sent);
        // 一帧音频都没有时，封装不应再等待音频
        CHECK(contains(g_dir + "/calls", "0:a:0") == (std::strcmp(mode, "dies") == 0));
    }
}

void testStopImmediately()
{
    const nodes::RecordOutputConfig config = makeConfig("short", "", "silent");
    nodes::RecordOutput output;
    Video video;
    const Clock::time_point start = Clock::now();
    CHECK(output.open(config) && video.write(output, 2));
    CHECK(output.finish() && msSince(start) < 3000);  // 还没等到第一帧音频就停止，视频仍要保存
    CHECK(videoOf(config.mp4_path) == video.sent);
}

void testLocalFailureIsReported()
{
    {
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(makeConfig("fail")));
        CHECK(!video.write(output, 200) && !output.finish());
    }
    nodes::RecordOutputConfig config = makeConfig("missing");
    config.ffmpeg = g_dir + "/no_such_ffmpeg";
    nodes::RecordOutput missing;
    CHECK(!missing.open(config) && !missing.finish());

    config = makeConfig("unused");
    config.mp4_path.clear();
    nodes::RecordOutput nothing;
    CHECK(!nothing.open(config));
    config.raw_path = "/proc/no/such/file.h264";
    nodes::RecordOutput unwritable;
    CHECK(!unwritable.open(config));
    config.raw_path = "/dev/full";  // 磁盘写满
    nodes::RecordOutput full;
    Video video;
    CHECK(full.open(config) && !video.write(full, 200) && !full.finish());
}

void testDestroyedWithoutFinish()
{
    const Clock::time_point start = Clock::now();
    {
        nodes::RecordOutput output;
        Video video;
        CHECK(output.open(makeConfig("dropped", "rtsp://ok", "ok")) && video.write(output, 20));
    }
    CHECK(msSince(start) < 6000);
}

std::size_t openFdCount()
{
    std::size_t count = 0;
    for (int fd = 0; fd < 256; ++fd) {
        count += ::fcntl(fd, F_GETFD) >= 0 ? 1U : 0U;
    }
    return count;
}

}  // namespace

int main(int argc, char **argv)
{
    const struct {
        const char *name;
        void (*run)();
    } tests[] = {
        {"keyframe", testKeyframe},
        {"adts", testAdtsSplitter},
        {"process", testProcess},
        {"writer", testPacketWriter},
        {"syncer", testDiskSyncer},
        {"preroll_buffer", testPrerollBuffer},
        {"audio_clock", testAudioClock},
        {"preroll", testPreroll},
        {"args", testMuxerArgs},
        {"normal", testEverythingWorks},
        {"segment_names", testSegmentNames},
        {"rtsp_stalled", testRtspStalled},
        {"rtsp_refused", testRtspRefusedOrMissing},
        {"rtsp_rejected", testRtspRejectedLate},
        {"rtsp_reconnects", testRtspReconnects},
        {"microphone", testMicrophoneProblems},
        {"stop_immediately", testStopImmediately},
        {"local_failure", testLocalFailureIsReported},
        {"destroyed", testDestroyedWithoutFinish},
    };

    char temp[] = "/tmp/test_record_output.XXXXXX";
    if (!::mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = temp;
    const Bytes frame = adtsFrame(40);
    writeFile(g_dir + "/ffmpeg", kFakeFfmpeg);
    writeFile(g_dir + "/arecord", kFakeArecord);
    writeFile(g_dir + "/frame", std::string(frame.begin(), frame.end()));
    ::setenv("FAKE_DIR", temp, 1);
    ::setenv("PATH", (g_dir + ":" + std::getenv("PATH")).c_str(), 1);
    std::signal(SIGPIPE, SIG_IGN);

    const std::size_t fds_before = openFdCount();
    for (const auto &test : tests) {
        if (argc > 1 && std::strcmp(argv[1], test.name) != 0) {
            continue;  // 可以只运行指定的一项
        }
        test.run();
    }
    CHECK(openFdCount() == fds_before);                                  // 没有泄漏描述符
    CHECK(::waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);  // 没有遗留子进程

    const std::string cleanup = "rm -r -- '" + g_dir + "'";
    if (g_failures == 0 && std::system(cleanup.c_str()) != 0) {
        std::printf("cannot remove %s\n", temp);
    }
    std::printf("test_record_output: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
