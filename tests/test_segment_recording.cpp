// 用真实的 ffmpeg 验证录像文件：分段之间不丢帧；ffmpeg 或录像程序被强制结束后，已录到的部分仍能播放。
// 不需要摄像头和麦克风，但 ffmpeg 要带 libx264 和 libx265。
// 强制结束进程不等于断电：断电还会丢失没有写到磁盘的数据，这里验证不了。

#include "nodes/RecordOutput.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <new>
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

// 麦克风用正弦波代替，按真实速度输出
const char *const kFakeArecord = R"(#!/bin/sh
exec ffmpeg -nostdin -v error -re -f lavfi -i sine=r=16000 -f s16le -flush_packets 1 pipe:1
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
    config.fps = kFps;
    config.segment_seconds = kSegmentSeconds;
    config.audio_enabled = audio;
    return config;
}

// 按真实速度送入 count 帧，返回实际送入的帧数。before_frame 在每帧之前调用
int writeFrames(nodes::RecordOutput &output, VideoCodec codec, int count,
                const std::function<void(int)> &before_frame = [](int) {})
{
    const std::vector<Bytes> frames = loadFrames(sourcePath(codec), codec);
    CHECK(static_cast<int>(frames.size()) >= count);
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < std::min(count, static_cast<int>(frames.size())); ++i) {
        std::this_thread::sleep_until(start + std::chrono::milliseconds(i * 1000 / kFps));
        before_frame(i);
        const Bytes &frame = frames[static_cast<std::size_t>(i)];
        media::EncodedVideoPacket packet;
        packet.data = const_cast<std::uint8_t *>(frame.data());
        packet.size = frame.size();
        packet.keyframe = i % kGop == 0;
        if (!output.writeVideo(packet)) {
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
    const std::vector<std::function<void()>> tests = {
        testSegments,
        testHevcAndSpecialPath,
        testWithoutSegments,
        [] { testMuxerKilled(50); },
        [] { testMuxerKilled(kSegmentFrames + 3); },
        [] { testMuxerKilled(2 * kSegmentFrames + 44); },
        [] { testAppKilled(kSegmentFrames + 1); },
        [] { testAppKilled(2 * kSegmentFrames + 44); },
    };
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
