// 用真实的 ffmpeg 验证录像文件：分段之间不丢帧；ffmpeg 或录像程序被强制结束后，已录到的部分仍能播放。
// 不需要摄像头和麦克风，但 ffmpeg 要带 libx264 和 libx265。
// 环境变量 MEDIAMTX 指定 RTSP 服务器程序时，再测试向真正的服务器推流，例如 MEDIAMTX=~/mediamtx/mediamtx。
// 强制结束进程不等于断电：断电还会丢失没有写到磁盘的数据，这里验证不了。

#include "nodes/ProcessNode.hpp"
#include "nodes/RecordOutput.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <new>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
using media::VideoCodec;

constexpr int kFps = 30;
constexpr int kGop = 30;
constexpr int kSegmentSeconds = 2;
constexpr int kSegmentFrames = kFps * kSegmentSeconds;
// 强制结束时允许丢失的帧数：没写完的一个分片，加上管道和 ffmpeg 内部的缓冲
constexpr int kMaxLostFrames = 2 * kGop;

// 每组测试在自己的进程中同时运行，结果放在共享内存里
struct Shared {
    std::atomic<int> checks{0};
    std::atomic<int> failures{0};
};
Shared *g_shared = nullptr;
std::string g_dir;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_shared->checks;                                                  \
        if (!(condition)) {                                                  \
            ++g_shared->failures;                                            \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

// 假麦克风，和真实的 arecord 一样每 250 ms 送出一批。环境变量：
// FAKE_MIC_STOP 是几秒后退出；FAKE_MIC_LOG 不为空时，只在第 2、6、12 秒各响 0.3 秒，
// 在第 3 秒丢掉 1 秒声音，并把开始录音的时刻写进这个文件。
const char *const kFakeArecord = R"(#!/usr/bin/env python3
import array, math, os, signal, sys, time
signal.signal(signal.SIGINT, signal.SIG_DFL)
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
stop, log = float(os.environ.get("FAKE_MIC_STOP", "1000")), os.environ.get("FAKE_MIC_LOG", "")
rate, period = 16000, 4000
start = time.monotonic()
if log:
    open(log, "w").write(str(start))
end = 0
while end < stop * rate:
    begin, end = end, end + period
    time.sleep(max(0.0, start + end / rate - time.monotonic()))
    if log and 3 * rate <= begin < 4 * rate:
        continue
    loud = lambda i: not log or 2.0 <= i / rate < 2.3 or 6.0 <= i / rate < 6.3 or 12.0 <= i / rate < 12.3
    data = array.array("h", [int(12000 * math.sin(i * 0.4)) if loud(i) else 0 for i in range(begin, end)])
    sys.stdout.buffer.write(data.tobytes())
    sys.stdout.flush()
)";

template <typename T>
T *sharedObject()
{
    void *memory = ::mmap(nullptr, sizeof(T), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        std::perror("mmap");
        std::exit(1);
    }
    return new (memory) T();
}

// 运行命令，返回标准输出和标准错误
std::string run(const std::string &command)
{
    std::string text;
    char buffer[4096];
    FILE *pipe = ::popen((command + " 2>&1").c_str(), "r");
    if (!pipe) {
        return "popen failed";
    }
    for (std::size_t count = 0; (count = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0U;) {
        text.append(buffer, count);
    }
    const int status = ::pclose(pipe);
    return status == 0 ? text : text + "exit status " + std::to_string(status);
}

std::string quoted(const std::string &path)
{
    return "'" + path + "'";  // 测试用的路径中没有单引号
}

bool exists(const std::string &path)
{
    return ::access(path.c_str(), F_OK) == 0;
}

// ---------- 视频源 ----------

// 编码器在每帧前加了分隔 NAL，按它切成一帧一帧
std::vector<Bytes> loadFrames(const std::string &path, VideoCodec codec)
{
    std::ifstream file(path, std::ios::binary);
    const Bytes data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::uint8_t delimiter[5] = {0, 0, 0, 1, static_cast<std::uint8_t>(codec == VideoCodec::H265 ? 0x46 : 0x09)};
    std::vector<Bytes> frames;
    auto begin = std::search(data.begin(), data.end(), delimiter, delimiter + 5);
    while (begin != data.end()) {
        const auto end = std::search(begin + 5, data.end(), delimiter, delimiter + 5);
        frames.emplace_back(begin, end);
        begin = end;
    }
    return frames;
}

std::string sourcePath(VideoCodec codec)
{
    return g_dir + (codec == VideoCodec::H265 ? "/source.h265" : "/source.h264");
}

bool makeSources()
{
    const std::string input = "ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=320x240:r=30:d=8 -pix_fmt yuv420p -preset ultrafast ";
    const std::string output = run(input + "-c:v libx264 -x264-params keyint=30:scenecut=0:bframes=0:aud=1 -f h264 " +
                                   sourcePath(VideoCodec::H264)) +
                               run(input + "-c:v libx265 -x265-params "
                                           "keyint=30:min-keyint=30:scenecut=0:bframes=0:aud=1:repeat-headers=1:log-level=none -f hevc " +
                                   sourcePath(VideoCodec::H265));
    if (!output.empty()) {
        std::printf("cannot create source video: %s\n", output.c_str());
    }
    return output.empty();
}

// ---------- 录像和检查 ----------

nodes::RecordOutputConfig makeConfig(const std::string &name, VideoCodec codec, bool audio)
{
    nodes::RecordOutputConfig config;
    config.mp4_path = g_dir + "/" + name + "/a.mp4";
    config.codec = codec;
    config.segment_seconds = kSegmentSeconds;
    config.audio_enabled = audio;
    return config;
}

// 按真实速度送入 count 帧，返回实际送入的帧数。before_frame 在每帧之前调用。
// 从第 g_pause_at 帧起，摄像头停顿 1 秒
int g_pause_at = 1000000;
std::int64_t g_first_frame_us = 0;
std::string g_source;  // 不为空时代替默认的视频源
double g_write_max_ms = 0.0;  // 送入一帧最长用了多久，以及是第几帧
int g_write_max_index = 0;

std::int64_t frameOffsetUs(int i)
{
    return static_cast<std::int64_t>(i) * 1000000 / kFps + (i >= g_pause_at ? 1000000 : 0);
}

int writeFrames(nodes::RecordOutput &output, VideoCodec codec, int count,
                const std::function<void(int)> &before_frame = [](int) {})
{
    const std::vector<Bytes> frames = loadFrames(g_source.empty() ? sourcePath(codec) : g_source, codec);
    CHECK(!frames.empty() && frames.size() % kGop == 0U);  // 视频源不够长时从头重复
    const Clock::time_point start = Clock::now();
    g_first_frame_us = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
    for (int i = 0; i < count && !frames.empty(); ++i) {
        std::this_thread::sleep_until(start + std::chrono::microseconds(frameOffsetUs(i)));
        before_frame(i);
        const Bytes &frame = frames[static_cast<std::size_t>(i) % frames.size()];
        media::EncodedVideoPacket packet;
        packet.data = const_cast<std::uint8_t *>(frame.data());
        packet.size = frame.size();
        packet.keyframe = i % kGop == 0;
        packet.time_us = g_first_frame_us + frameOffsetUs(i);
        const Clock::time_point before = Clock::now();
        const bool written = output.writeVideo(packet);
        const double elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - before).count();
        if (elapsed_ms > g_write_max_ms) {
            g_write_max_ms = elapsed_ms;
            g_write_max_index = i;
        }
        if (!written) {
            return i;
        }
    }
    return count;
}

int packetCount(const std::string &path, const char *stream)
{
    return std::atoi(run(std::string("ffprobe -v error -count_packets -show_entries stream=nb_read_packets -of csv=p=0 "
                                     "-select_streams ") + stream + " " + quoted(path)).c_str());
}

double duration(const std::string &path)
{
    return std::atof(run("ffprobe -v error -show_entries format=duration -of csv=p=0 " + quoted(path)).c_str());
}

// 解码整个文件，没有任何错误时返回空字符串
std::string decodeErrors(const std::string &path)
{
    return run("ffmpeg -nostdin -v error -i " + quoted(path) + " -f null -");
}

std::vector<std::string> segmentsOf(const std::string &mp4_path)
{
    std::vector<std::string> paths;
    for (int i = 0;; ++i) {
        char suffix[32];
        std::snprintf(suffix, sizeof(suffix), "_part%03d.mp4", i);
        const std::string path = mp4_path.substr(0, mp4_path.size() - 4U) + suffix;
        if (!exists(path)) {
            return paths;
        }
        paths.push_back(path);
    }
}

// 命令行中包含 text 的 ffmpeg 进程，没有时返回 -1
pid_t findFfmpeg(const std::string &text)
{
    pid_t found = -1;
    DIR *proc = ::opendir("/proc");
    while (const dirent *entry = proc ? ::readdir(proc) : nullptr) {
        const pid_t pid = std::atoi(entry->d_name);
        if (pid <= 0) {
            continue;
        }
        std::ifstream file("/proc/" + std::string(entry->d_name) + "/cmdline", std::ios::binary);
        const std::string line((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (line.compare(0, 6, "ffmpeg") == 0 && line.find(text) != std::string::npos) {
            found = pid;
        }
    }
    if (proc) {
        ::closedir(proc);
    }
    return found;
}

// 中断后的录像：除最后一段外都完整，最后一段能播放，总共只少很短一部分
void checkInterrupted(const std::string &name, const std::string &mp4_path, int sent)
{
    const std::vector<std::string> segments = segmentsOf(mp4_path);
    CHECK(!segments.empty());
    int total = 0;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const int frames = packetCount(segments[i], "v");
        total += frames;
        if (i + 1U < segments.size()) {
            CHECK(frames == kSegmentFrames && decodeErrors(segments[i]).empty());
        } else if (frames > 0) {  // 刚切换到新的一段就中断时，里面还没有画面
            CHECK(duration(segments[i]) > 0.0 && decodeErrors(segments[i]).empty());
        }
    }
    std::printf("%s: sent=%d saved=%d segments=%zu\n", name.c_str(), sent, total, segments.size());
    CHECK(total <= sent + 1 && total >= sent - kMaxLostFrames);
}

// ---------- 测试 ----------

// 有声录像：每段都从关键帧开始，时长正确，帧数加起来不多不少
void testSegments()
{
    const nodes::RecordOutputConfig config = makeConfig("normal", VideoCodec::H264, true);
    const int sent = 3 * kSegmentFrames + 20;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    CHECK(writeFrames(output, config.codec, sent) == sent && output.finish());
    CHECK(std::string(output.audioStatus()) == "ok");
    CHECK(output.syncStats().files == 4U && output.syncStats().errors == 0U);

    const std::vector<std::string> segments = segmentsOf(config.mp4_path);
    CHECK(segments.size() == 4U && !exists(config.mp4_path));
    CHECK(!segments.empty() && output.recordPath() == segments[0]);
    for (std::size_t i = 0; i < segments.size(); ++i) {
        CHECK(packetCount(segments[i], "v") == (i < 3U ? kSegmentFrames : 20));
        CHECK(packetCount(segments[i], "a") > 0);
        CHECK(decodeErrors(segments[i]).empty());
        if (i < 3U) {
            CHECK(duration(segments[i]) > 1.9 && duration(segments[i]) < 2.3);
        }
    }
}

// H.265、无声，路径中有空格、中文和百分号
void testHevcAndSpecialPath()
{
    const nodes::RecordOutputConfig config = makeConfig("录像 50%d", VideoCodec::H265, false);
    const int sent = kSegmentFrames + 10;
    nodes::RecordOutput output;
    CHECK(output.open(config) && writeFrames(output, config.codec, sent) == sent && output.finish());
    const std::vector<std::string> segments = segmentsOf(config.mp4_path);
    CHECK(segments.size() == 2U);
    if (segments.size() == 2U) {
        CHECK(packetCount(segments[0], "v") == kSegmentFrames && packetCount(segments[1], "v") == 10);
        CHECK(decodeErrors(segments[0]).empty() && decodeErrors(segments[1]).empty());
    }
}

void testWithoutSegments()
{
    nodes::RecordOutputConfig config = makeConfig("single", VideoCodec::H264, true);
    config.segment_seconds = 0;
    const int sent = kSegmentFrames + 15;
    nodes::RecordOutput output;
    CHECK(output.open(config) && writeFrames(output, config.codec, sent) == sent && output.finish());
    CHECK(segmentsOf(config.mp4_path).empty() && packetCount(config.mp4_path, "v") == sent);
    CHECK(packetCount(config.mp4_path, "a") > 0 && decodeErrors(config.mp4_path).empty());
}

std::vector<double> videoTimes(const std::string &path)
{
    std::istringstream lines(run("ffprobe -v error -show_entries packet=pts_time -of csv=p=0 -select_streams v " + quoted(path)));
    std::vector<double> times;
    for (std::string line; std::getline(lines, line);) {
        times.push_back(std::atof(line.c_str()));
    }
    return times;
}

// 声音重新响起的时刻
std::vector<double> beepTimes(const std::string &path)
{
    const std::string text = run("ffmpeg -nostdin -hide_banner -i " + quoted(path) + " -vn -af silencedetect=n=-30dB:d=0.3 -f null -");
    const std::string mark = "silence_end: ";
    std::vector<double> times;
    for (std::size_t pos = text.find(mark); pos != std::string::npos; pos = text.find(mark, pos + 1U)) {
        times.push_back(std::atof(text.c_str() + pos + mark.size()));
    }
    return times;
}

// ---------- 真正的 RTSP 服务器 ----------

std::string readText(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

bool waitUntil(const std::function<bool()> &condition, int timeout_ms = 5000)
{
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!condition()) {
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// 只监听本机，只开 RTSP。推流要用户名和密码，观看不用
class RtspServer {
public:
    // original_time：转发时保留推流端的时间。服务器默认按收到的时刻重新计时，声音到得比画面晚，会有误差
    explicit RtspServer(const std::string &name, bool original_time = false)
        : log_(g_dir + "/" + name + "_server.log"), config_(g_dir + "/" + name + "_server.yml"),
          address_("127.0.0.1:" + std::to_string(20000 + ::getpid() % 10000))
    {
        std::ofstream file(config_);
        file << "logDestinations: [file]\nlogFile: " << log_ << "\nrtspAddress: " << address_ << "\nrtspTransports: [tcp]\n"
             << "rtmp: false\nhls: false\nwebrtc: false\nsrt: false\nmoq: false\n"
             << "authInternalUsers:\n- user: camera\n  pass: test\n  permissions: [{action: publish}]\n"
             << "- user: any\n  permissions: [{action: read}]\n"
             << "pathDefaults:\n  useAbsoluteTimestamp: " << (original_time ? "yes" : "no") << "\npaths:\n  all_others:\n";
    }

    void start()
    {
        std::remove(log_.c_str());
        CHECK(process_.start({std::getenv("MEDIAMTX"), config_}));
        // 几个测试同时第一次启动它时，从磁盘读入程序可能要好几秒
        CHECK(waitUntil([this] { return readText(log_).find("started with listeners") != std::string::npos; }, 20000));
    }
    void signal(int number) { process_.sendSignal(number); }
    void kill()
    {
        process_.sendSignal(SIGKILL);
        process_.wait();
    }
    bool publishing() const { return readText(log_).find("is publishing to path 'live'") != std::string::npos; }
    std::string publishUrl(const std::string &password = "test") const { return "rtsp://camera:" + password + "@" + address_ + "/live"; }
    std::string readUrl() const { return "rtsp://" + address_ + "/live"; }

private:
    std::string log_;
    std::string config_;
    std::string address_;
    nodes::ProcessNode process_;
};

// 像普通观看端一样连接服务器，把收到的内容存成文件
bool startViewer(nodes::ProcessNode &viewer, const RtspServer &server, const std::string &output)
{
    return viewer.start({"ffmpeg", "-nostdin", "-v", "error", "-rtsp_transport", "tcp", "-i", server.readUrl(), "-c", "copy", output});
}

// 能解出多少帧画面。中途加入时，第一个关键帧之前的画面解不出来，这是正常的
int decodedFrames(const std::string &path)
{
    return std::atoi(run("ffprobe -v quiet -count_frames -show_entries stream=nb_read_frames -of csv=p=0 -select_streams v " + quoted(path)).c_str());
}

void checkLocal(const std::string &path, int sent)
{
    CHECK(packetCount(path, "v") == sent && decodeErrors(path).empty());
}

// 两个观看端，一个在 5 秒后才加入
void testServerViewers(VideoCodec codec)
{
    const std::string name = codec == VideoCodec::H265 ? "server_h265" : "server_h264";
    RtspServer server(name);
    server.start();
    nodes::RecordOutputConfig config = makeConfig(name, codec, true);
    config.segment_seconds = 0;
    config.rtsp_url = server.publishUrl();
    nodes::ProcessNode viewers[2];
    const std::string files[2] = {g_dir + "/" + name + "_1.mkv", g_dir + "/" + name + "_2.mkv"};
    int joined = -1;
    const int sent = 300;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    CHECK(writeFrames(output, codec, sent, [&](int index) {
              if (joined < 0 && index % 10 == 0 && server.publishing()) {
                  joined = index;
                  CHECK(startViewer(viewers[0], server, files[0]));
              }
              if (index == 150) {
                  CHECK(joined >= 0 && std::string(output.rtspStatus()) == "streaming");
                  CHECK(startViewer(viewers[1], server, files[1]));
              }
          }) == sent && output.finish());
    CHECK(viewers[0].wait(5000) && viewers[1].wait(5000));
    checkLocal(config.mp4_path, sent);
    const int frames[2] = {decodedFrames(files[0]), decodedFrames(files[1])};
    std::printf("%s: published after %d frames, viewers got %d and %d of %d frames\n", name.c_str(), joined, frames[0], frames[1], sent);
    CHECK(frames[0] >= sent - joined - 2 * kGop && frames[1] >= sent - 150 - 2 * kGop);
    CHECK(packetCount(files[0], "a") > 0 && packetCount(files[1], "a") > 0);
}

// 服务器在录像开始之后才启动，之后又被强制结束并重启
void testServerRestarts()
{
    const std::string name = "server_restarts";
    const std::string received = g_dir + "/" + name + ".mkv";
    RtspServer server(name);
    nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    config.segment_seconds = 0;
    config.rtsp_url = server.publishUrl();
    nodes::ProcessNode viewer;
    int lost = -1;
    int back = -1;
    const int sent = 660;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    CHECK(writeFrames(output, config.codec, sent, [&](int index) {
              const std::string status = output.rtspStatus();
              if (index == 60) {
                  CHECK(status != "streaming");
                  server.start();
              } else if (index == 330) {
                  CHECK(status == "streaming" && server.publishing());
                  server.kill();
              } else if (index == 390) {
                  server.start();
              }
              if (index > 330 && lost < 0 && status == "reconnecting") {
                  lost = index;
              }
              if (index > 390 && back < 0 && index % 10 == 0 && server.publishing()) {
                  back = index;
                  CHECK(startViewer(viewer, server, received));
              }
          }) == sent);
    CHECK(std::string(output.rtspStatus()) == "streaming" && output.finish() && viewer.wait(5000));
    checkLocal(config.mp4_path, sent);
    const int frames = decodedFrames(received);
    std::printf("%s: killed at 330, noticed at %d, restarted at 390, published at %d, viewer got %d frames, write_max=%.1f ms\n",
                name.c_str(), lost, back, frames, g_write_max_ms);
    CHECK(lost > 0 && back > 0 && frames >= sent - back - 2 * kGop);
}

// 服务器卡住：连接还在，但不再接收数据。用接近实际的 8 Mbps 码率
void testServerHangs()
{
    const std::string name = "server_hangs";
    RtspServer server(name);
    server.start();
    nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    config.segment_seconds = 0;
    config.bitrate = 8000000;
    config.rtsp_url = server.publishUrl();
    g_source = g_dir + "/source_8m.h264";
    int lost = -1;
    int back = -1;
    const int sent = 900;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    CHECK(writeFrames(output, config.codec, sent, [&](int index) {
              const std::string status = output.rtspStatus();
              if (index == 150) {
                  CHECK(status == "streaming");
                  server.signal(SIGSTOP);
              } else if (index == 600) {
                  server.signal(SIGCONT);
              }
              if (index > 150 && lost < 0 && status == "reconnecting") {
                  lost = index;
              }
              if (index > 600 && back < 0 && status == "streaming") {
                  back = index;
              }
          }) == sent && output.finish());
    checkLocal(config.mp4_path, sent);
    std::printf("%s: stopped at 150, noticed at %d, resumed at 600, streaming at %d, write_max=%.1f ms at %d\n", name.c_str(), lost,
                back, g_write_max_ms, g_write_max_index);
    CHECK(lost > 0 && back > 0);
    CHECK(g_write_max_ms < 100.0);
}

// 密码错误：不能显示正在推流
void testServerRejects()
{
    const std::string name = "server_rejects";
    RtspServer server(name);
    server.start();
    nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    config.segment_seconds = 0;
    config.rtsp_url = server.publishUrl("wrong");
    bool streaming = false;
    const int sent = 300;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    CHECK(writeFrames(output, config.codec, sent, [&](int) {
              streaming = streaming || std::string(output.rtspStatus()) == "streaming";
          }) == sent && output.finish());
    CHECK(!streaming && !server.publishing());
    checkLocal(config.mp4_path, sent);
}

enum class SyncMode { Local, Direct, Server };

// 摄像头停顿 1 秒，麦克风在另一个时刻丢掉 1 秒声音，之后画面和声音仍在各自的时刻。
// 推流由另一个 ffmpeg 接收并保存（直接接收，或者从服务器观看），它中途才接上，所以以停顿的位置为准检查。
void testSync(SyncMode mode)
{
    const bool rtsp = mode != SyncMode::Local;
    const std::string name = mode == SyncMode::Local ? "sync" : mode == SyncMode::Direct ? "sync_rtsp" : "sync_server";
    const std::string received = g_dir + "/" + name + ".mkv";
    RtspServer server(name, true);
    bool joined = false;
    nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    config.segment_seconds = 0;
    nodes::ProcessNode receiver;
    if (mode == SyncMode::Server) {
        server.start();
        config.rtsp_url = server.publishUrl();
    } else if (rtsp) {
        config.rtsp_url = "rtsp://127.0.0.1:" + std::to_string(20000 + ::getpid() % 20000) + "/live";
        CHECK(receiver.start({"ffmpeg", "-nostdin", "-v", "error", "-rtsp_flags", "listen", "-i", config.rtsp_url, "-c", "copy", received}));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    // 从服务器观看要等推流开始约 5 秒后才有画面：保留原始时间时，服务器要先收到 ffmpeg 的时间报告
    g_pause_at = mode == SyncMode::Server ? 270 : 125;
    const double resumed = static_cast<double>(frameOffsetUs(g_pause_at)) / 1e6;
    const std::string log = g_dir + "/" + name + "_mic";
    ::setenv("FAKE_MIC_LOG", log.c_str(), 1);
    const int sent = mode == SyncMode::Server ? 420 : 200;
    nodes::RecordOutput output;
    CHECK(output.open(config) && writeFrames(output, config.codec, sent, [&](int index) {
              if (mode == SyncMode::Server && !joined && index % 5 == 0 && server.publishing()) {
                  joined = startViewer(receiver, server, received);
              }
          }) == sent && output.finish());
    CHECK(!rtsp || receiver.wait(5000));

    const std::string path = rtsp ? received : config.mp4_path;
    const std::vector<double> times = videoTimes(path);
    const auto after = std::adjacent_find(times.begin(), times.end(), [](double a, double b) { return b - a > 0.9; });
    CHECK(after != times.end());
    if (after == times.end()) {
        return;
    }
    const double shift = *(after + 1) - resumed;  // 文件中的时间减去录像中的时间
    if (!rtsp) {
        double worst = 0.0;
        for (std::size_t i = 0; i < times.size(); ++i) {
            worst = std::max(worst, std::fabs(times[i] - static_cast<double>(frameOffsetUs(static_cast<int>(i))) / 1e6));
        }
        CHECK(times.size() == static_cast<std::size_t>(sent) && worst < 0.002);
    }

    double mic_start = 0.0;
    std::ifstream(log) >> mic_start;
    const double base = mic_start - static_cast<double>(g_first_frame_us) / 1e6 + shift;
    const std::vector<double> beeps = beepTimes(path);
    for (const double at : mode == SyncMode::Server ? std::vector<double>{12.0} : std::vector<double>{2.0, 6.0}) {
        double error = 1000.0;
        for (const double beep : beeps) {
            error = std::fabs(beep - base - at) < std::fabs(error) ? beep - base - at : error;
        }
        std::printf("%s: %zu frames, beep at %.0f s, error=%.0f ms\n", name.c_str(), times.size(), at, error * 1000.0);
        CHECK(std::fabs(error) < (mode == SyncMode::Direct ? 0.1 : 0.045));
    }
    // 刚接上时，ffmpeg 接收端给开头几帧相同的时间，检查时间的 null 输出会报错，所以重新编排时间后再解码
    CHECK(mode == SyncMode::Server ? decodedFrames(path) > 0
          : rtsp ? run("ffmpeg -nostdin -v error -i " + quoted(path) + " -map 0:v -vf setpts=N/30/TB -f null -").empty()
               : decodeErrors(path).empty());
}

// 麦克风在 2.5 秒后失灵：画面继续录，而且不能因为等声音而迟迟不写进文件
void testMicrophoneDies(bool killed)
{
    ::setenv("FAKE_MIC_STOP", "2.5", 1);
    const std::string name = killed ? "mic_dies_killed" : "mic_dies";
    const nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    const int sent = 3 * kSegmentFrames + 40;
    nodes::RecordOutput output;
    CHECK(output.open(config));
    writeFrames(output, config.codec, sent, [&](int index) {
        if (killed && index == sent - 5) {
            const pid_t pid = findFfmpeg(g_dir + "/" + name + "/");
            CHECK(pid > 0 && ::kill(pid, SIGKILL) == 0);
        }
    });
    CHECK(std::string(output.audioStatus()) == "unavailable");
    CHECK(output.finish() != killed);
    if (killed) {
        checkInterrupted(name, config.mp4_path, sent - 5);
        return;
    }
    const std::vector<std::string> segments = segmentsOf(config.mp4_path);
    CHECK(segments.size() == 4U);
    int total = 0;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        total += packetCount(segments[i], "v");
        CHECK(decodeErrors(segments[i]).empty() && (packetCount(segments[i], "a") > 0) == (i < 2U));
    }
    CHECK(total == sent);
}

// 录到第 frame 帧时强制结束 ffmpeg
void testMuxerKilled(int frame)
{
    const std::string name = "muxer_killed_" + std::to_string(frame);
    const nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    nodes::RecordOutput output;
    CHECK(output.open(config));
    writeFrames(output, config.codec, frame + 30, [&](int index) {
        if (index == frame) {
            const pid_t pid = findFfmpeg(g_dir + "/" + name + "/");
            CHECK(pid > 0 && ::kill(pid, SIGKILL) == 0);
        }
    });
    CHECK(!output.finish());  // 必须报告录像不完整
    checkInterrupted(name, config.mp4_path, frame);
}

// 录到第 frame 帧时强制结束整个录像程序
void testAppKilled(int frame)
{
    const std::string name = "app_killed_" + std::to_string(frame);
    const nodes::RecordOutputConfig config = makeConfig(name, VideoCodec::H264, true);
    std::fflush(stdout);
    const pid_t app = ::fork();
    if (app == 0) {
        nodes::RecordOutput output;
        CHECK(output.open(config));
        writeFrames(output, config.codec, frame + 1, [&](int index) {
            if (index == frame) {
                ::raise(SIGKILL);
            }
        });
        ::_exit(1);
    }
    int status = 0;
    CHECK(::waitpid(app, &status, 0) == app && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    // ffmpeg 读到管道结束后自己收尾，不能一直留着
    const Clock::time_point start = Clock::now();
    while (findFfmpeg(g_dir + "/" + name + "/") > 0 && Clock::now() - start < std::chrono::seconds(5)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(findFfmpeg(g_dir + "/" + name + "/") < 0);
    checkInterrupted(name, config.mp4_path, frame);
}

}  // namespace

int main()
{
    char temp[] = "/tmp/test_segment_recording.XXXXXX";
    if (!::mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = temp;
    g_shared = sharedObject<Shared>();
    std::ofstream(g_dir + "/arecord") << kFakeArecord;
    ::chmod((g_dir + "/arecord").c_str(), 0755);
    ::setenv("PATH", (g_dir + ":" + std::getenv("PATH")).c_str(), 1);
    std::signal(SIGPIPE, SIG_IGN);
    if (!makeSources()) {
        return 1;
    }

    // 中断的时刻：第一段中间、刚过切换点、某个分片中间
    std::vector<std::function<void()>> tests = {
        testSegments,
        testHevcAndSpecialPath,
        testWithoutSegments,
        [] { testSync(SyncMode::Local); },
        [] { testSync(SyncMode::Direct); },
        [] { testMicrophoneDies(false); },
        [] { testMicrophoneDies(true); },
        [] { testMuxerKilled(50); },
        [] { testMuxerKilled(kSegmentFrames + 3); },
        [] { testMuxerKilled(2 * kSegmentFrames + 44); },
        [] { testAppKilled(kSegmentFrames + 1); },
        [] { testAppKilled(2 * kSegmentFrames + 44); },
    };
    if (std::getenv("MEDIAMTX")) {
        const std::string error = run("ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=1280x720:r=30:d=4 -vf noise=alls=30:allf=t "
                                      "-pix_fmt yuv420p -c:v libx264 -preset ultrafast -b:v 8M -maxrate 8M -bufsize 4M "
                                      "-x264-params keyint=30:scenecut=0:bframes=0:aud=1 -f h264 " + g_dir + "/source_8m.h264");
        CHECK(error.empty());
        tests = {
            [] { testSync(SyncMode::Server); },
            [] { testServerViewers(VideoCodec::H264); },
            [] { testServerViewers(VideoCodec::H265); },
            testServerRestarts,
            testServerHangs,
            testServerRejects,
        };
    }
    std::fflush(stdout);
    for (const auto &test : tests) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            test();
            std::fflush(stdout);
            ::_exit(0);
        }
        CHECK(pid > 0);
    }
    int status = 0;
    while (::wait(&status) > 0) {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);  // 测试进程自己没有崩溃
    }

    const int checks = g_shared->checks;
    const int failures = g_shared->failures;
    if (failures == 0) {
        run("rm -r -- " + quoted(g_dir));
    } else {
        std::printf("files kept in %s\n", temp);
    }
    std::printf("test_segment_recording: checks=%d failures=%d\nresult=%s\n", checks, failures, failures ? "fail" : "pass");
    return failures ? 1 : 0;
}
