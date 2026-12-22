// 输出模块单元测试：用临时目录里的假 ffmpeg 和假 arecord 模拟各种故障，
// 验证推流和麦克风出问题时本地录像仍然完整。不验证真实 ffmpeg 的参数和封装结果。

#include "media/AnnexB.hpp"
#include "nodes/FfmpegMuxer.hpp"
#include "nodes/AdtsSplitter.hpp"
#include "nodes/RecordOutput.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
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
save() {
  [[ " $* " == *" pipe:4 "* ]] && { cat <&4 >"$name.audio" & }
  cat <&3 >"$name"
  wait
}
case "$out" in
  pipe:1) exec cat ;;
  *fail.mp4) exit 1 ;;
  *.mp4) name="$out"; save "$@" ;;
  rtsp://ok) name="$FAKE_DIR/rtsp"; save "$@" ;;
  rtsp://refused) exit 1 ;;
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
  dies) for i in 1 2 3; do cat "$FAKE_DIR/frame"; done; exit 1 ;;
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
    CHECK(has(args(true, true), "-c copy -c:a aac ") && has(args(true, true), "-analyzeduration 1000000 "));
    CHECK(!has(args(true, false), "-c:a") && !has(args(true, false), "pipe:4"));
    CHECK(has(args(false, true), "-bsf:a aac_adtstoasc ") && !has(args(true, true), "-bsf:a"));
    CHECK(!has(args(false, false), "-bsf:a"));
    CHECK(!has(args(false, true), "-c:a") && has(args(false, true), "-analyzeduration 100000 "));

    // 不分段时也要分片，中断后才能播放。推流不受分段影响
    CHECK(has(args(false, true), "-movflags +frag_keyframe+empty_moov") && !has(args(false, true), "-f segment"));
    CHECK(has(args(false, true, 60), "-f segment -segment_time 60 "));
    CHECK(has(args(false, true, 60), "-segment_format_options movflags=+frag_keyframe+empty_moov"));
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
    CHECK(readFile(config.mp4_path) == video.sent && readFile(config.raw_path) == video.sent);
    CHECK(output.writerStats().bytes == video.sent.size());
    CHECK(output.syncStats().syncs >= 3 && output.syncStats().files == 1 && output.syncStats().errors == 0);

    const Bytes audio = readFile(config.mp4_path + ".audio");
    CHECK(audio.size() >= 40U * 20U && audio.size() % 40U == 0U && audio[0] == 0xFF);
    // 推流从某个关键帧开始，之后与录像一致
    const Bytes rtsp = readFile(g_dir + "/rtsp");
    CHECK(rtsp.size() > 5000 && rtsp[4] == 0x65);
    CHECK(rtsp.size() <= video.sent.size() && std::equal(rtsp.rbegin(), rtsp.rend(), video.sent.rbegin()));
    CHECK(contains(g_dir + "/calls", "-f h264") && contains(g_dir + "/calls", "-rtsp_transport tcp"));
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
    CHECK(readFile(config.mp4_path) == video.sent);
}

void testRtspRefusedOrMissing()
{
    const nodes::RecordOutputConfig config = makeConfig("refused", "rtsp://refused");
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config) && video.write(output, 100));
    CHECK(output.finish() && readFile(config.mp4_path) == video.sent);
    CHECK(std::string(output.rtspStatus()) == "disabled");
}

void testRtspReconnects()
{
    const nodes::RecordOutputConfig config = makeConfig("flaky", "rtsp://flaky");
    nodes::RecordOutput output;
    Video video;
    CHECK(output.open(config));
    CHECK(video.write(output, 200, 1000, 10));
    CHECK(output.finish() && readFile(config.mp4_path) == video.sent);
    const Bytes rtsp = readFile(g_dir + "/rtsp");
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
        CHECK(output.finish() && readFile(config.mp4_path) == video.sent);
        // 一帧音频都没有时，封装不应再等待音频
        CHECK(contains(g_dir + "/calls", "pipe:4") == (std::strcmp(mode, "dies") == 0));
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
    CHECK(readFile(config.mp4_path) == video.sent);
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
        {"args", testMuxerArgs},
        {"normal", testEverythingWorks},
        {"segment_names", testSegmentNames},
        {"rtsp_stalled", testRtspStalled},
        {"rtsp_refused", testRtspRefusedOrMissing},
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
