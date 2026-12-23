// 录像程序整个流程的测试：普通录像、待机预录、待机中直接停止、开始录像失败、NPU 卡死、识别车牌。
// 摄像头、编码器和 NPU 用假的代替（编码器依次送出事先编好的画面），其余是真实代码和真实的 ffmpeg（要带 libx264）。

#include "fake_rknn.hpp"
#include "media/AnnexB.hpp"
#include "nodes/RecordAppPipeline.hpp"
#include "nodes/VideoEncoderNode.hpp"

#include <algorithm>
#include <atomic>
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
#include <new>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utime.h>
#include <vector>

extern "C" {
#include "min_demo/mpp_encoder.h"
#include "min_demo/mpp_frame_memory.h"
#include "min_demo/v4l2_capture.h"
}

namespace {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

constexpr int kFps = 30;
constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 240;

struct Shared {
    std::atomic<int> checks{0};
    std::atomic<int> failures{0};
};
Shared *g_shared = nullptr;
std::string g_dir;
int g_encoder_limited_range = -1;  // 打开编码器时收到的亮度范围
std::vector<Bytes> g_frames;  // 编好的画面，每 30 帧一个关键帧

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_shared->checks;                                                  \
        if (!(condition)) {                                                  \
            ++g_shared->failures;                                            \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool waitUntil(const std::function<bool()> &condition, int timeout_ms = 10000)
{
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!condition()) {
        if (Clock::now() > deadline) {
            return false;
        }
        sleepMs(10);
    }
    return true;
}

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

std::string readText(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

bool exists(const std::string &path)
{
    return ::access(path.c_str(), F_OK) == 0;
}

bool makeFrames()
{
    const std::string path = g_dir + "/source.h264";
    const std::string error = run("ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=320x240:r=30:d=8 -pix_fmt yuv420p -c:v libx264 "
                                  "-preset ultrafast -x264-params keyint=30:scenecut=0:bframes=0:aud=1 -f h264 " + path);
    if (!error.empty()) {
        std::printf("cannot create source video: %s\n", error.c_str());
        return false;
    }
    const std::string text = readText(path);
    const Bytes data(text.begin(), text.end());
    const std::uint8_t delimiter[5] = {0, 0, 0, 1, 9};
    auto begin = std::search(data.begin(), data.end(), delimiter, delimiter + 5);
    while (begin != data.end()) {
        const auto end = std::search(begin + 5, data.end(), delimiter, delimiter + 5);
        g_frames.emplace_back(begin, end);
        begin = end;
    }
    return g_frames.size() == 240U;
}

// ---------- 在子进程中运行录像程序 ----------

// Plates：一直有一辆车；PassingCar：分成 2 秒一段，名单中的车在第 kCarFrom 次检测时出现，第 kCarUntil 次之前离开
enum class Ai { Off, NpuHangs, Plates, PassingCar, PlateReaderFails };
constexpr std::size_t kCarFrom = 90;
constexpr std::size_t kCarUntil = 165;

class App {
public:
    App(const std::string &name, int frame_count, int preroll_seconds, Ai ai = Ai::Off) : dir_(g_dir + "/" + name)
    {
        ::mkdir(dir_.c_str(), 0755);
        std::ofstream(dir_ + "/app.conf") << "DEVICE=/dev/fake\nWIDTH=320\nHEIGHT=240\nFPS=30\nPIXEL_FORMAT=NV12\nCODEC=h264\n"
                                             "BITRATE=1000000\nGOP=30\nPREVIEW_PORT=0\nPREVIEW_ENABLE=" << (ai == Ai::Plates) << "\nFRAME_COUNT=" << frame_count
                                          << "\nOUTPUT_PATH=" << dir_ << "/raw.h264\nMP4_OUTPUT_PATH=" << dir_ << "/raw.mp4\n";
        std::fflush(stdout);
        pid_ = ::fork();
        if (pid_ == 0) {
            ::setenv("RECORD_APP_LIVE_MUX", "1", 1);
            ::setenv("RECORD_APP_STATUS_PATH", (dir_ + "/status.json").c_str(), 1);
            ::setenv("RECORD_APP_ACTIVE_FILE", active().c_str(), 1);
            if (preroll_seconds > 0) {
                ::setenv("RECORD_APP_PREROLL_SEC", std::to_string(preroll_seconds).c_str(), 1);
            } else {
                ::setenv("RECORD_APP_LIVE_MUX_OUTPUT", mp4().c_str(), 1);
            }
            if (ai != Ai::Off) {
                std::ofstream(dir_ + "/model.rknn") << (ai == Ai::NpuHangs ? "fake" : "plate_detect");
                ::setenv("RECORD_APP_AI_ENABLE", "1", 1);
                ::setenv("RECORD_APP_AI_MODEL", (dir_ + "/model.rknn").c_str(), 1);
                g_fake_rknn.reset();
                g_fake_rknn.hang = ai == Ai::NpuHangs;
            }
            if (ai == Ai::Plates || ai == Ai::PassingCar || ai == Ai::PlateReaderFails) {
                std::ofstream(dir_ + "/reader.rknn") << "plate_read";
                ::setenv("RECORD_APP_AI_PLATE_MODEL", (dir_ + "/reader.rknn").c_str(), 1);
                ::setenv("RECORD_APP_AI_RESULT_PATH", results().c_str(), 1);
                ::setenv("RECORD_APP_AI_INTERVAL", "1", 1);
                ::setenv("RECORD_APP_AI_ADAPTIVE", "0", 1);  // 车在第几次检测时出现是固定的，频率不能变
                g_fake_rknn.putPlate(1, 1, 20, 20, 0.6F, 0.3F, 0.9F, false, {-1, -0.4F, 1, -0.4F, 1, 0.4F, -1, 0.4F});
                const FakeRknn::Reading car{{1, 0, 52, 0, 43, 0, 44, 0, 45, 0, 46, 0, 47}, 1};
                g_fake_rknn.readings.assign(1000, car);
                std::ofstream(dir_ + "/watch.csv") << (ai == Ai::PassingCar ? "京A12345,模拟：套牌\n" : "京A12346,别的车\n");
                std::ofstream(dir_ + "/mark.sh") << "exec python3 scripts/record_app_status.py mark - --active '" << active() << "'\n";
                ::setenv("RECORD_APP_PLATE_WATCHLIST", (dir_ + "/watch.csv").c_str(), 1);
                ::setenv("RECORD_APP_MARK_SCRIPT", (dir_ + "/mark.sh").c_str(), 1);
                if (ai == Ai::PassingCar) {
                    ::setenv("RECORD_APP_SEGMENT_SEC", "2", 1);
                    g_fake_rknn.readings.assign(kCarFrom, {});
                    g_fake_rknn.readings.resize(kCarUntil, car);
                }
                if (ai == Ai::PlateReaderFails) {
                    g_fake_rknn.fail = "rknn_run";
                    g_fake_rknn.fail_model = FakeRknn::PlateRead;
                }
            }
            if (!std::freopen((dir_ + "/log").c_str(), "w", stdout) || ::dup2(STDOUT_FILENO, STDERR_FILENO) < 0) {
                ::_exit(99);
            }
            const int code = nodes::runRecordAppPipeline((dir_ + "/app.conf").c_str());
            std::fflush(stdout);
            ::_exit(code);
        }
    }

    std::string mp4() const { return dir_ + "/a.mp4"; }
    std::string segment() const { return dir_ + "/a_part000.mp4"; }
    std::string active() const { return dir_ + "/active"; }
    std::string results() const { return dir_ + "/ai.jsonl"; }
    std::string file(const std::string &name) const { return dir_ + "/" + name; }

    void requestStart(const std::string &path) const
    {
        std::ofstream(active() + ".tmp") << path << "\n";
        CHECK(std::rename((active() + ".tmp").c_str(), active().c_str()) == 0);
    }

    // 状态文件中一项的值，字符串不带引号
    std::string field(const std::string &key) const
    {
        const std::string json = readText(dir_ + "/status.json");
        std::size_t pos = json.find("\"" + key + "\"");
        pos = pos == std::string::npos ? pos : json.find(':', pos);
        pos = pos == std::string::npos ? pos : json.find_first_not_of(" \"", pos + 1U);
        return pos == std::string::npos ? "" : json.substr(pos, json.find_first_of("\",}\n", pos) - pos);
    }

    // 返回退出码，被信号结束或 20 秒内没有退出时返回 -1
    int stop(int signal = SIGINT) const
    {
        int status = 0;
        if (signal > 0) {
            ::kill(pid_, signal);
        }
        pid_t ended = 0;
        if (!waitUntil([&]() { return (ended = ::waitpid(pid_, &status, WNOHANG)) != 0; }, 20000)) {
            std::printf("%s: still running, killed\n", dir_.c_str());
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, &status, 0);
            return -1;
        }
        return ended == pid_ && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

private:
    std::string dir_;
    pid_t pid_ = -1;
};

// 假摄像头第 index 帧画面的颜色，相邻的帧不相同
std::uint8_t frameMark(std::uint64_t index)
{
    return static_cast<std::uint8_t>(index % 200U + 20U);
}

// 编码器可以直接读取的画面内存
struct FrameBuffer {
    Bytes pixels;
    std::atomic<bool> writing;
};

int videoFrames(const std::string &path)
{
    return std::atoi(run("ffprobe -v error -count_packets -show_entries stream=nb_read_packets -of csv=p=0 -select_streams v " + path).c_str());
}

double streamSeconds(const std::string &path, const char *stream)
{
    // 分片 MP4 的头里没有时长，用最后一包的时间
    const std::string times = run(std::string("ffprobe -v error -show_entries packet=pts_time -of csv=p=0 -select_streams ") + stream +
                                  " " + path + " | sort -n | tail -n 1");
    return std::atof(times.c_str());
}

std::string decodeErrors(const std::string &path)
{
    return run("ffmpeg -nostdin -v error -i " + path + " -f null -");
}

// ---------- 测试 ----------

void testNormalRecording()
{
    const App app("normal", 75, 0);
    CHECK(app.stop(0) == 0);
    CHECK(app.field("state") == "stopped" && app.field("last_record_result") == "completed");
    CHECK(app.field("preroll_ms") == "0" && app.field("segment_count") == "1" && app.field("audio_status") == "ok");
    CHECK(app.field("time_warning").empty());
    CHECK(videoFrames(app.segment()) == 75 && decodeErrors(app.segment()).empty());
}

// 系统时间早于已有的录像：提示，录像不受影响。从待机开始时也一样
void testWrongClock()
{
    const auto addRecording = [](const std::string &folder, std::time_t modified) {
        const struct utimbuf times = {modified, modified};
        std::ofstream(folder + "/old_part000.mp4") << "x";
        return ::utime((folder + "/old_part000.mp4").c_str(), &times) == 0;
    };
    ::mkdir((g_dir + "/clock").c_str(), 0755);
    CHECK(addRecording(g_dir + "/clock", std::time(nullptr) + 3600));
    const App direct("clock", 45, 0);
    const App standby("clock_standby", 0, 1);
    CHECK(waitUntil([&]() { return standby.field("startup_state") == "capturing"; }));
    CHECK(addRecording(g_dir + "/clock_standby", std::time(nullptr) + 3600) && standby.field("time_warning").empty());
    standby.requestStart(standby.mp4());
    CHECK(waitUntil([&]() { return standby.field("time_warning").find("早于已有录像") != std::string::npos; }));
    CHECK(standby.field("state") == "running" && standby.stop() == 0);
    CHECK(direct.stop(0) == 0 && direct.field("last_record_result") == "completed");
    CHECK(direct.field("time_warning").find("早于已有录像") != std::string::npos);
    CHECK(readText(direct.file("log")).find("system time looks wrong") != std::string::npos);
    CHECK(videoFrames(direct.segment()) == 45 && decodeErrors(direct.segment()).empty());
}

// 磁盘慢时，保存要花较长时间，不能算进录像时长
void testSlowSave()
{
    // 只让写 MP4 的 ffmpeg 晚 1.5 秒退出
    const std::string bin = g_dir + "/slow_save_bin";
    std::string ffmpeg = run("command -v ffmpeg");
    ffmpeg.erase(ffmpeg.find_last_not_of('\n') + 1U);
    ::mkdir(bin.c_str(), 0755);
    std::ofstream(bin + "/ffmpeg") << "#!/bin/sh\ncase \"$*\" in *a_part*) ;; *) exec " << ffmpeg << " \"$@\" ;; esac\n"
                                   << ffmpeg << " \"$@\"\ncode=$?\nsleep 1.5\nexit $code\n";
    ::chmod((bin + "/ffmpeg").c_str(), 0755);
    ::setenv("PATH", (bin + ":" + std::getenv("PATH")).c_str(), 1);

    const App app("slow_save", 75, 0);
    CHECK(waitUntil([&]() { return app.field("state") == "stopping"; }));
    const Clock::time_point stopping = Clock::now();
    CHECK(app.stop(0) == 0);
    CHECK(Clock::now() - stopping > std::chrono::milliseconds(1200));
    CHECK(app.field("last_record_result") == "completed" && videoFrames(app.segment()) == 75);
    const int elapsed_ms = std::atoi(app.field("recording_elapsed_ms").c_str());
    CHECK(elapsed_ms >= 2200 && elapsed_ms <= 3100);
    std::printf("slow save: elapsed_ms=%d\n", elapsed_ms);
}

// 待机 4 秒多再开始，录像要从 2 到 3 秒之前的关键帧开始，中间不丢帧，声音和画面对齐
void testPreroll()
{
    const App app("preroll", 5, 2);  // 待机后开始的录像不受 FRAME_COUNT 限制
    CHECK(waitUntil([&]() { return app.field("state") == "standby" && app.field("startup_state") == "capturing"; }));
    sleepMs(4300);
    CHECK(app.field("state") == "standby" && app.field("recording_active") == "false" && app.field("last_record_path").empty());
    CHECK(!exists(app.segment()));

    app.requestStart(app.mp4());
    CHECK(waitUntil([&]() { return app.field("recording_active") == "true"; }, 1000));
    CHECK(app.field("state") == "running" && app.field("last_record_path") == app.segment());
    const int preroll_ms = std::atoi(app.field("preroll_ms").c_str());
    CHECK(preroll_ms >= 2000 && preroll_ms <= 3100);
    sleepMs(2500);
    CHECK(app.stop() == 0);
    CHECK(app.field("state") == "stopped" && app.field("last_record_result") == "stopped");

    const int frames = videoFrames(app.segment());
    const double expected = std::atof(app.field("recording_elapsed_ms").c_str()) * kFps / 1000.0;
    const double video = streamSeconds(app.segment(), "v:0");
    const double audio = streamSeconds(app.segment(), "a:0");
    std::printf("preroll: preroll_ms=%d frames=%d expected=%.1f video=%.2fs audio=%.2fs\n", preroll_ms, frames, expected, video, audio);
    CHECK(std::fabs(frames - expected) <= 9.0);
    CHECK(std::fabs(video - audio) < 0.35);
    CHECK(decodeErrors(app.segment()).empty());
}

// 待机后立即开始，还没有攒够时间
void testPrerollTooShort()
{
    const App app("short", 0, 10);
    app.requestStart(app.mp4());
    CHECK(waitUntil([&]() { return app.field("recording_active") == "true"; }));
    sleepMs(1500);
    CHECK(app.stop(SIGTERM) == 0 && app.field("last_record_result") == "stopped");
    CHECK(videoFrames(app.segment()) >= 40 && decodeErrors(app.segment()).empty());
}

void testStandbyStopped()
{
    const App app("standby", 0, 2);
    CHECK(waitUntil([&]() { return app.field("startup_state") == "capturing"; }));
    sleepMs(500);
    CHECK(app.stop() == 0);
    CHECK(app.field("state") == "stopped" && app.field("last_record_result") == "none" && app.field("error_code").empty());
    CHECK(!exists(app.segment()) && !exists(app.mp4()));
}

void testStartFails()
{
    const App app("fails", 0, 2);
    CHECK(waitUntil([&]() { return app.field("startup_state") == "capturing"; }));
    app.requestStart("/proc/no_such_folder/a.mp4");
    CHECK(app.stop(0) == 1);
    CHECK(app.field("state") == "error" && app.field("last_record_result") == "failed");
}

// 日志里 encoder_summary 的 direct_frames
int directFrames(const App &app)
{
    const std::string log = readText(app.file("log"));
    const std::size_t pos = log.find(" direct_frames=");
    return pos == std::string::npos ? -1 : std::atoi(log.c_str() + pos + 15U);
}

// 画面不复制就直接编码；可以关掉，方便对比
void testDirectEncode()
{
    const App direct("direct", 45, 0);
    ::setenv("RECORD_APP_DIRECT_ENCODE", "0", 1);
    const App copied("copied", 45, 0);
    CHECK(direct.stop(0) == 0 && copied.stop(0) == 0);
    CHECK(directFrames(direct) > 0 && directFrames(copied) == 0);
    for (const App *app : {&direct, &copied}) {
        CHECK(videoFrames(app->segment()) == 45 && decodeErrors(app->segment()).empty());
    }
}

// NPU 永远不返回：录像完整，程序仍能自己退出，否则摄像头一直被占用，下一次录像开始不了
// 画面的亮度范围要传给编码器
void testVideoRange()
{
    DemoPipelineConfig config{};
    media::MediaFrame format;
    nodes::VideoEncoderNode node;
    format.width = kWidth;
    format.height = kHeight;
    for (const bool limited : {true, false}) {
        format.limited_range = limited;
        CHECK(node.open(config, format) && (g_encoder_limited_range != 0) == limited);
    }
}

void testNpuHangs()
{
    const App app("npu_hangs", 75, 0, Ai::NpuHangs);
    CHECK(app.stop(0) == 0);
    CHECK(app.field("state") == "stopped" && app.field("last_record_result") == "completed");
    CHECK(app.field("ai_status") == "unavailable");
    CHECK(videoFrames(app.segment()) == 75 && decodeErrors(app.segment()).empty());
}

// NPU 处理不过来：检测频率自动降低，录像不受影响
void testAiSlowsDown()
{
    const App app("ai_slows_down", 150, 0, Ai::NpuHangs);
    CHECK(waitUntil([&]() { return app.field("ai_slow_reason") == "ai_busy"; }));
    CHECK(std::atoi(app.field("ai_interval").c_str()) >= 2);
    CHECK(app.stop(0) == 0);
    CHECK(readText(app.file("log")).find("ai interval 1 -> 2 reason=ai_busy") != std::string::npos);
    CHECK(videoFrames(app.segment()) == 150 && decodeErrors(app.segment()).empty());
}

// 边录像边识别车牌
void testPlates()
{
    const App app("plates", 75, 0, Ai::Plates);
    // 顺便检查给界面的预览地址：没有写 PREVIEW_BIND 时只监听本机
    CHECK(waitUntil([&]() { return app.field("preview_status") == "ok"; }));
    CHECK(app.field("preview_url").find("http://127.0.0.1:") == 0U);
    CHECK(app.field("preview_url").find("/stream.mjpg") != std::string::npos);
    CHECK(app.stop(0) == 0);
    CHECK(app.field("last_record_result") == "completed" && videoFrames(app.segment()) == 75);
    const std::string results = readText(app.results());
    CHECK(results.find("\"plate\":\"京A12345\"") != std::string::npos && results.find("\"color\":\"蓝色\"") != std::string::npos);

    // 同一辆车只记一次；不在名单中，不标记重点
    const std::string records = readText(app.file("a_plates.jsonl"));
    CHECK(std::count(records.begin(), records.end(), '\n') == 1 && records.find("\"hit\":false") != std::string::npos);
    CHECK(!exists(app.file("a_part000.keep")));
}

// 逐帧的画面校验值，按显示顺序排列。times 不为空时返回每帧的时刻（秒）
std::vector<std::string> frameHashes(const std::string &input, std::vector<double> *times = nullptr)
{
    std::istringstream lines(run("ffmpeg -nostdin -v error -i " + input + " -map 0:v -vsync 0 -f framemd5 -"));
    std::vector<std::string> hashes;
    double time_base = 0.0;
    for (std::string line; std::getline(lines, line);) {
        long numerator = 0;
        long denominator = 1;
        long long pts = 0;
        if (std::sscanf(line.c_str(), "#tb 0: %ld/%ld", &numerator, &denominator) == 2) {
            time_base = static_cast<double>(numerator) / static_cast<double>(denominator);
        } else if (std::sscanf(line.c_str(), "0, %*d, %lld,", &pts) == 1) {
            hashes.push_back(line.substr(line.rfind(' ') + 1U));
            if (times) {
                times->push_back(static_cast<double>(pts) * time_base);
            }
        }
    }
    return hashes;
}

// 按 find_plate.py 给出的文件和秒数打开录像，看到的必须正好是第一次认出这辆车的那一帧
void checkPlace(const App &app)
{
    // 编码器依次送出 g_frames，所以第 n 帧画面就是源视频的第 n 帧
    const std::string results = readText(app.results());
    const std::size_t seen = results.rfind("\"frame_seq\":", results.find("\"plate\":\"京A12345\""));
    CHECK(seen != std::string::npos);
    const std::vector<std::string> source = frameHashes(g_dir + "/source.h264");
    const std::string want = source.at(std::strtoul(results.c_str() + seen + 12, nullptr, 10) % source.size());

    const std::string place = run("python3 scripts/find_plate.py 京A12345 --hits --dir " + app.file(""));
    CHECK(std::count(place.begin(), place.end(), '\n') == 1 && place.find("[命中：模拟：套牌]") != std::string::npos);
    const std::size_t path = place.find('/');
    const std::size_t end = place.find(" 第 ");
    CHECK(path != std::string::npos && end != std::string::npos);
    const double seconds = std::atof(place.c_str() + std::min(place.size(), end + std::strlen(" 第 ")));
    std::vector<double> times;
    const std::vector<std::string> frames = frameHashes(place.substr(path, end - path), &times);
    const auto nearest = std::min_element(times.begin(), times.end(), [seconds](double a, double b) {
        return std::fabs(a - seconds) < std::fabs(b - seconds);
    });
    const bool right = nearest != times.end() && frames[static_cast<std::size_t>(nearest - times.begin())] == want;
    CHECK(right);
    std::printf("place: %s", place.c_str());
}

// 名单中的车经过：能在分段录像里找到它，它出现过的分段都标为重点，离开之后的不标
void testPassingCar()
{
    const App app("passing_car", 255, 0, Ai::PassingCar);
    app.requestStart(app.mp4());  // 平时由运行脚本写入，标记脚本要读取
    CHECK(app.stop(0) == 0);
    CHECK(app.field("last_record_result") == "completed" && app.field("segment_count") == "5");
    CHECK(app.field("last_hit_plate") == "京A12345" && app.field("last_hit_reason") == "模拟：套牌");
    CHECK(!app.field("last_hit_id").empty() && readText(app.file("a_plates.jsonl")).find(app.field("last_hit_id")) != std::string::npos);
    // 第 3 秒出现，第 5.5 秒离开：在第 2、3 段中；标记时会带上前一段
    CHECK(exists(app.file("a_part001.keep")) && exists(app.file("a_part002.keep")));
    CHECK(!exists(app.file("a_part003.keep")) && !exists(app.file("a_part004.keep")));
    checkPlace(app);

    // 上传程序认得录像程序写的记录
    const std::string message = run("python3 -B -c \"import sys, json; sys.path.insert(0, 'scripts'); import plate_uploader; "
                                    "print(json.dumps(plate_uploader.to_message(json.loads(open(sys.argv[1]).readline()), 'cam01'), "
                                    "ensure_ascii=False))\" " + app.file("a_plates.jsonl"));
    CHECK(message.find("\"PlateNo\": \"京A12345\"") != std::string::npos && message.find("\"Hit\": true") != std::string::npos);

    // 断电时分段时间没有写完整，仍然能找到
    std::ofstream(app.file("a_segments.csv")) << "a_part000.mp4,0.000000,2.0";
    checkPlace(app);
    std::remove(app.file("a_segments.csv").c_str());
    checkPlace(app);
}

// 预录之后再识别到：时间从预录的开头算起
void testPassingCarAfterPreroll()
{
    const App app("passing_car_preroll", 5, 2, Ai::PassingCar);
    CHECK(waitUntil([&]() { return app.field("state") == "standby" && app.field("startup_state") == "capturing"; }));
    sleepMs(3700);
    CHECK(!exists(app.file("a_plates.jsonl")));
    app.requestStart(app.mp4());
    CHECK(waitUntil([&]() { return readText(app.file("a_plates.jsonl")).find("京A12345") != std::string::npos; }));
    sleepMs(500);
    CHECK(app.stop() == 0);
    checkPlace(app);
}

// 车牌识别一直失败：只关闭 AI，录像完整
void testPlateReaderFails()
{
    const App app("plate_reader_fails", 75, 0, Ai::PlateReaderFails);
    CHECK(app.stop(0) == 0);
    CHECK(app.field("state") == "stopped" && app.field("last_record_result") == "completed");
    CHECK(app.field("ai_status") == "unavailable" && readText(app.results()).empty());
    CHECK(videoFrames(app.segment()) == 75 && decodeErrors(app.segment()).empty());
}

}  // namespace

// ---------- 假的摄像头和编码器 ----------

extern "C" {

uint32_t v4l2_capture_parse_pixfmt(const char *name)
{
    return std::strcmp(name, "NV12") == 0 ? V4L2_PIX_FMT_NV12 : 0U;
}

const char *v4l2_capture_pixfmt_name(uint32_t)
{
    return "NV12";
}

size_t v4l2_capture_frame_size(uint32_t width, uint32_t height, uint32_t)
{
    return static_cast<size_t>(width) * height * 3U / 2U;
}

int v4l2_capture_open(V4L2Capture *capture, const char *, uint32_t width, uint32_t height, uint32_t pixfmt, uint32_t)
{
    *capture = V4L2Capture{};
    capture->fd = 1000;  // 只表示已经打开
    capture->width = width;
    capture->height = height;
    capture->pixfmt = pixfmt;
    capture->bytesperline = capture->stride_y = capture->stride_uv = width;
    capture->frame_size = capture->sizeimage = v4l2_capture_frame_size(width, height, pixfmt);
    return 0;
}

int v4l2_capture_dequeue(V4L2Capture *capture, V4L2CaptureFrame *frame, int)
{
    static Bytes image(v4l2_capture_frame_size(kWidth, kHeight, V4L2_PIX_FMT_NV12));
    static const Clock::time_point start = Clock::now();
    const Clock::time_point due = start + std::chrono::microseconds(capture->stats.frames * 1000000U / kFps);
    std::this_thread::sleep_until(due);
    std::fill(image.begin(), image.end(), frameMark(capture->stats.frames));
    frame->data = image.data();
    frame->size = image.size();
    frame->timestamp_ns = static_cast<std::uint64_t>(std::chrono::nanoseconds(due.time_since_epoch()).count());
    ++capture->stats.frames;
    return 0;
}

int v4l2_capture_requeue(V4L2Capture *, const V4L2CaptureFrame *)
{
    return 0;
}

void v4l2_capture_close(V4L2Capture *capture)
{
    capture->fd = -1;
}

const char *mpp_encoder_codec_name(MppEncoderCodec)
{
    return "h264";
}

int mpp_encoder_open(MppEncoder *encoder, const MppEncoderConfig *config)
{
    encoder->config = *config;
    g_encoder_limited_range = config->limited_range;
    encoder->buffer_size = 320U * 256U * 3U / 2U;
    encoder->direct_frames = 0;
    return 0;
}

int mpp_encoder_accepts_direct(const MppEncoder *)
{
    return 1;
}

void *mpp_frame_memory_open(void)
{
    static int memory;
    return &memory;
}

void mpp_frame_memory_close(void *) {}

void *mpp_frame_memory_alloc(void *, size_t size, void **data)
{
    // 第 1 块申请失败：这一帧要改为复制，不影响录像
    static int count = 0;
    if (count++ == 0) {
        *data = nullptr;
        return nullptr;
    }
    auto *buffer = new FrameBuffer{Bytes(size), false};
    *data = buffer->pixels.data();
    return buffer;
}

void mpp_frame_memory_free(void *buffer)
{
    delete static_cast<FrameBuffer *>(buffer);
}

int mpp_frame_memory_begin_write(void *buffer)
{
    static_cast<FrameBuffer *>(buffer)->writing = true;
    return 0;
}

int mpp_frame_memory_end_write(void *buffer)
{
    static_cast<FrameBuffer *>(buffer)->writing = false;
    return 0;
}

int mpp_encoder_write_headers(MppEncoder *, MppEncoderPacketCallback, void *)
{
    return 0;  // 每个关键帧都自带参数头
}

int mpp_encoder_encode_frame(MppEncoder *encoder, const void *raw, size_t size, void *raw_buffer, int eos, int64_t, MppEncoderPacketCallback callback, void *opaque)
{
    static std::size_t index = 0;
    // 送来的必须是第 index 帧，而且编码期间没有被后面的画面覆盖
    const auto *pixels = static_cast<const std::uint8_t *>(raw);
    const std::uint8_t mark = frameMark(index);
    CHECK(size == static_cast<std::size_t>(kWidth) * kHeight * 3U / 2U);
    if (raw_buffer) {
        const auto *buffer = static_cast<const FrameBuffer *>(raw_buffer);
        CHECK(buffer->pixels.data() == raw && buffer->pixels.size() >= encoder->buffer_size);
        CHECK(!buffer->writing);  // 写完并且同步过
        ++encoder->direct_frames;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    CHECK(std::all_of(pixels, pixels + size, [mark](std::uint8_t pixel) { return pixel == mark; }));
    const Bytes &data = g_frames[index++ % g_frames.size()];
    return callback(opaque, data.data(), data.size(), eos);
}

void mpp_encoder_close(MppEncoder *) {}

}  // extern "C"

int main()
{
    char temp[] = "/tmp/test_record_pipeline.XXXXXX";
    void *memory = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (!::mkdtemp(temp) || memory == MAP_FAILED) {
        std::perror("test_record_pipeline");
        return 1;
    }
    g_dir = temp;
    g_shared = new (memory) Shared();
    // 麦克风用正弦波代替，按真实速度输出
    std::ofstream(g_dir + "/arecord") << "#!/bin/sh\nexec ffmpeg -nostdin -v error -re -f lavfi -i sine=r=16000 -f s16le -flush_packets 1 pipe:1\n";
    ::chmod((g_dir + "/arecord").c_str(), 0755);
    ::setenv("PATH", (g_dir + ":" + std::getenv("PATH")).c_str(), 1);
    if (!makeFrames()) {
        return 1;
    }

    std::fflush(stdout);
    for (const auto test : {testNormalRecording, testWrongClock, testDirectEncode, testVideoRange, testSlowSave, testPreroll, testPrerollTooShort, testStandbyStopped, testStartFails, testNpuHangs, testAiSlowsDown,
                            testPlates, testPlateReaderFails, testPassingCar, testPassingCarAfterPreroll}) {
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
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    const int failures = g_shared->failures;
    if (failures == 0) {
        run("rm -r -- '" + g_dir + "'");
    } else {
        std::printf("files kept in %s\n", temp);
    }
    std::printf("test_record_pipeline: checks=%d failures=%d\nresult=%s\n", g_shared->checks.load(), failures, failures ? "fail" : "pass");
    return failures ? 1 : 0;
}
