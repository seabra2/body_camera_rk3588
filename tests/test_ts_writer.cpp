// MPEG-TS 打包的测试。先用独立的解析代码检查结构，再交给真实的 ffmpeg（要带 libx264、libx265），
// 确认掉帧、超长录像和没有分隔 NAL 时，MP4 中的时间都正确。

#include "nodes/AdtsSplitter.hpp"
#include "nodes/TsWriter.hpp"
#include "ts_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using media::VideoCodec;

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

void append(Bytes &out, const Bytes &data)
{
    out.insert(out.end(), data.begin(), data.end());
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

Bytes readFile(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// ---------- 结构 ----------

// 各种长度都要能原样取出，特别是刚好填满一个包和差一两个字节的情况
void testEverySize()
{
    nodes::TsWriter writer(VideoCodec::H264, true);
    Bytes ts;
    std::vector<Bytes> video;
    std::vector<Bytes> audio;
    for (std::size_t size = 1; size <= 600U; ++size) {
        video.emplace_back(size, static_cast<std::uint8_t>(size));
        audio.emplace_back(size, static_cast<std::uint8_t>(size + 7U));
        const auto time_us = static_cast<std::int64_t>(size * 33333U);
        const Bytes packets = writer.video(video.back().data(), size, size % 30U == 1U, time_us);
        CHECK(!packets.empty() && packets.size() % nodes::TsWriter::kPacketSize == 0U);
        append(ts, packets);
        append(ts, writer.audio(audio.back().data(), size, time_us + 5000));
    }
    const TsContent content = parseTs(ts);
    if (!content.error.empty()) {
        std::printf("%s\n", content.error.c_str());
    }
    CHECK(content.error.empty() && content.video_type == 0x1B && content.audio_type == 0x0F);
    CHECK(content.video.size() == 600U && content.audio.size() == 600U);
    bool same = content.video.size() == 600U && content.audio.size() == 600U;
    for (std::size_t i = 0; same && i < 600U; ++i) {
        const double seconds = 1.0 + static_cast<double>(i + 1U) * 0.033333;
        same = content.video[i].data == video[i] && content.audio[i].data == audio[i] && content.video[i].keyframe == (i % 30U == 0U) &&
               std::fabs(content.video[i].seconds - seconds) < 0.0001 && std::fabs(content.audio[i].seconds - seconds - 0.005) < 0.0001;
    }
    CHECK(same);
}

void testTables()
{
    nodes::TsWriter writer(VideoCodec::H265, false);
    const Bytes big(1000000, 0x55);  // 超过 PES 长度字段能表示的范围
    Bytes ts = writer.video(big.data(), big.size(), true, 0);
    append(ts, writer.video(big.data(), 10, false, 33333));
    const TsContent content = parseTs(ts);
    CHECK(content.error.empty() && content.video_type == 0x24 && content.audio_type == 0);
    CHECK(content.video.size() == 2U && content.video[0].data == big && content.video[1].data.size() == 10U);

    // 从中间的关键帧开始接收也能找到节目信息
    append(ts, writer.video(big.data(), 100, true, 66667));
    const Bytes tail(ts.end() - 3 * 188, ts.end());
    const TsContent late = parseTs(tail);
    CHECK(late.error.empty() && late.video.size() == 1U && late.video_type == 0x24);
}

// ---------- 真实的 ffmpeg ----------

// 去掉每帧开头的分隔 NAL：MPP 编码器不输出它，要确认没有它也能正确分帧
std::vector<Bytes> loadFrames(const std::string &path, VideoCodec codec)
{
    const Bytes data = readFile(path);
    const bool h265 = codec == VideoCodec::H265;
    const std::uint8_t mark[5] = {0, 0, 0, 1, static_cast<std::uint8_t>(h265 ? 0x46 : 0x09)};
    const std::ptrdiff_t mark_size = h265 ? 7 : 6;
    std::vector<Bytes> frames;
    auto begin = std::search(data.begin(), data.end(), mark, mark + 5);
    while (begin != data.end()) {
        const auto end = std::search(begin + 5, data.end(), mark, mark + 5);
        frames.emplace_back(begin + mark_size, end);
        begin = end;
    }
    return frames;
}

std::vector<double> packetTimes(const std::string &path, const char *stream)
{
    std::istringstream lines(run(std::string("ffprobe -v error -show_entries packet=pts_time -of default=nw=1:nk=1 -select_streams ") +
                                 stream + " " + path));
    std::vector<double> times;
    for (std::string line; std::getline(lines, line);) {
        times.push_back(std::atof(line.c_str()));
    }
    return times;
}

// 第 45 帧之后停顿 0.5 秒，声音不断。start_us 用来模拟已经录了很久
void testWithFfmpeg(VideoCodec codec, std::int64_t start_us)
{
    const std::string name = codec == VideoCodec::H265 ? "h265" : "h264";
    const std::vector<Bytes> frames = loadFrames(g_dir + "/source." + name, codec);
    const Bytes aac = readFile(g_dir + "/source.aac");
    std::vector<Bytes> sound;
    nodes::AdtsSplitter splitter;
    splitter.feed(aac.data(), aac.size(), [&](const std::uint8_t *data, std::size_t size) { sound.emplace_back(data, data + size); });
    CHECK(frames.size() == 120U && sound.size() >= 70U);

    const auto videoTime = [](std::size_t i) { return static_cast<std::int64_t>(i) * 1000000 / 30 + (i >= 45U ? 500000 : 0); };
    nodes::TsWriter writer(codec, true);
    Bytes ts;
    std::size_t next_sound = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        for (; next_sound < sound.size() && static_cast<std::int64_t>(next_sound) * 64000 < videoTime(i); ++next_sound) {
            append(ts, writer.audio(sound[next_sound].data(), sound[next_sound].size(), start_us + static_cast<std::int64_t>(next_sound) * 64000));
        }
        append(ts, writer.video(frames[i].data(), frames[i].size(), i % 30U == 0U, start_us + videoTime(i)));
    }
    const std::string input = g_dir + "/" + name + ".ts";
    const std::string output = g_dir + "/" + name + ".mp4";
    std::ofstream(input, std::ios::binary).write(reinterpret_cast<const char *>(ts.data()), static_cast<std::streamsize>(ts.size()));
    CHECK(run("ffmpeg -nostdin -v error -y -analyzeduration 100000 -f mpegts -i pipe:0 -map 0:v -map 0:a -c copy -bsf:a aac_adtstoasc "
              "-movflags +frag_keyframe+empty_moov+default_base_moof " + output + " <" + input).empty());

    const std::vector<double> times = packetTimes(output, "v");
    const std::vector<double> sound_times = packetTimes(output, "a");
    CHECK(times.size() == frames.size() && sound_times.size() >= next_sound - 1U);
    double worst = 0.0;
    for (std::size_t i = 0; i < std::min(times.size(), frames.size()); ++i) {
        worst = std::max(worst, std::fabs(times[i] - times[0] - static_cast<double>(videoTime(i)) / 1000000.0));
    }
    CHECK(worst < 0.002);  // 每一帧都在原来的时刻
    CHECK(!times.empty() && !sound_times.empty() && std::fabs(times.back() - sound_times.back()) < 0.1);
    CHECK(run("ffmpeg -nostdin -v error -i " + output + " -f null -").empty());
}

}  // namespace

int main()
{
    char temp[] = "/tmp/test_ts_writer.XXXXXX";
    if (!::mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = temp;
    const std::string input = "ffmpeg -nostdin -v error -f lavfi -i testsrc2=s=320x240:r=30:d=4 -pix_fmt yuv420p -preset ultrafast ";
    const std::string error =
        run(input + "-c:v libx264 -x264-params keyint=30:scenecut=0:bframes=0:aud=1 -f h264 " + g_dir + "/source.h264") +
        run(input + "-c:v libx265 -x265-params keyint=30:min-keyint=30:scenecut=0:bframes=0:aud=1:repeat-headers=1:log-level=none -f hevc " +
            g_dir + "/source.h265") +
        run("ffmpeg -nostdin -v error -f lavfi -i sine=r=16000:d=5 -c:a aac -b:a 64k -f adts " + g_dir + "/source.aac");
    if (!error.empty()) {
        std::printf("cannot create source: %s\n", error.c_str());
        return 1;
    }

    testEverySize();
    testTables();
    testWithFfmpeg(VideoCodec::H264, 0);
    testWithFfmpeg(VideoCodec::H265, 0);
    // 时间戳有 33 位，约 26.5 小时后从 0 重新开始。从回绕前 2 秒开始录
    testWithFfmpeg(VideoCodec::H264, (1LL << 33U) * 100 / 9 - 3000000);

    if (g_failures == 0) {
        run("rm -r -- '" + g_dir + "'");
    } else {
        std::printf("files kept in %s\n", temp);
    }
    std::printf("test_ts_writer: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
