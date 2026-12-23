// 车牌识别结果的后续处理：投票去重、比对名单、写记录、标记重点。不需要模型和开发板。

#include "nodes/PlateMonitor.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using nodes::AiDetection;
using nodes::PlateVoter;
using nodes::PlateVoterConfig;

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

AiDetection plate(const std::string &text, float score = 0.95F, const char *color = "蓝色")
{
    AiDetection item;
    item.label = "plate";
    item.plate = nodes::PlateInfo{text, score, color, false, {}};
    return item;
}

// ---------- 投票和去重 ----------

// 按每 166 毫秒一帧（30 帧/秒，每 5 帧检测一次）送入，记下新确认的车牌号
class Road {
public:
    explicit Road(const PlateVoterConfig &config = {}) : voter_(config) {}

    void see(const std::vector<AiDetection> &detections, int frames = 1)
    {
        for (int i = 0; i < frames; ++i) {
            now_ms_ += 166;
            visible_ = 0;
            for (const PlateVoter::Sighting &sighting : voter_.update(now_ms_, detections)) {
                ++visible_;
                if (sighting.first) {
                    confirmed_ += sighting.vehicle->text + " ";
                    last_ = *sighting.vehicle;
                }
            }
        }
    }
    void wait(int ms) { now_ms_ += ms; }

    // 上次调用之后新确认的
    std::string take() { return std::exchange(confirmed_, ""); }
    int visible() const { return visible_; }  // 最近一帧里看到的已确认车辆数
    const PlateVoter::Vehicle &last() const { return last_; }
    std::int64_t now() const { return now_ms_; }

private:
    PlateVoter voter_;
    std::int64_t now_ms_ = 0;
    std::string confirmed_;
    PlateVoter::Vehicle last_;
    int visible_ = 0;
};

void testOneVehicle()
{
    Road road;
    road.see({plate("京A12345", 0.9F)}, 2);
    CHECK(road.take().empty() && road.visible() == 0);  // 票数不够
    road.see({plate("京A12345", 0.97F)});
    CHECK(road.take() == "京A12345 " && road.visible() == 1);
    CHECK(road.last().first_seen_ms == 166 && road.last().last_seen_ms == 498);
    CHECK(road.last().score == 0.97F && std::string(road.last().color) == "蓝色");

    // 一直看着、短暂遮挡、画面晃动：都不重复记录
    road.see({plate("京A12345")}, 1000);
    road.see({}, 60);
    CHECK(road.visible() == 0);
    road.see({plate("京A12345")}, 10);
    road.wait(59000);
    road.see({plate("京A12345")}, 10);
    CHECK(road.take().empty() && road.visible() == 1);

    // 离开很久后再出现，算新的一次
    road.wait(60001);
    road.see({plate("京A12345")}, 10);
    CHECK(road.take() == "京A12345 ");
}

void testMisread()
{
    // 个别帧认错、漏认或多认一个字，确认的仍是正确的
    Road road;
    for (const char *text : {"京A12346", "京A12345", "京A1234", "京A12345", "京A123455", "津A12345", "京A12345"}) {
        road.see({plate(text)});
    }
    CHECK(road.take() == "京A12345 ");
    // 确认之后再认错，也不产生新记录
    road.see({plate("京A12346")}, 20);
    CHECK(road.take().empty() && road.visible() == 1);

    // 正确和错误的票数一样多时先不确认
    Road tie;
    for (int i = 0; i < 4; ++i) {
        tie.see({plate("京A12345")});
        tie.see({plate("京A12346")});
    }
    CHECK(tie.take() == "京A12345 ");  // 第 3 票时领先一票
    Road even;
    for (const char *text : {"京A12345", "京A12346", "京A12346", "京A12345"}) {
        even.see({plate(text)});
    }
    CHECK(even.take().empty());

    // 得分低的、没认全的不参与投票
    Road low;
    low.see({plate("京A12345", 0.79F)}, 20);
    low.see({plate("A1234")}, 20);
    low.see({plate("")}, 20);
    AiDetection person;
    person.label = "person";
    low.see({person}, 20);
    CHECK(low.take().empty());

    // 票要在几秒之内
    Road slow;
    for (int i = 0; i < 10; ++i) {
        slow.see({plate("京A12345")});
        slow.wait(3000);
    }
    CHECK(slow.take().empty());
}

void testSimilarVehicles()
{
    // 同一帧里只差一个字：是两辆车
    Road road;
    road.see({plate("京A12345"), plate("京A12346")}, 3);
    CHECK(road.take() == "京A12345 京A12346 " && road.visible() == 2);
    road.see({plate("京A12346"), plate("京A12345")}, 30);
    road.see({plate("京A12346")}, 30);
    CHECK(road.take().empty());

    // 第二辆后来才出现，也要分开
    Road later;
    later.see({plate("京A12345")}, 10);
    later.see({plate("京A12346"), plate("京A12345")}, 3);
    CHECK(later.take() == "京A12345 京A12346 ");

    // 前一辆离开几秒后，车牌相近的另一辆才出现
    Road next;
    next.see({plate("京A12345")}, 10);
    next.wait(5001);
    next.see({plate("京A12346")}, 3);
    CHECK(next.take() == "京A12345 京A12346 ");

    // 同一个车牌被检测到两次，只算一票
    Road twice;
    twice.see({plate("京A12345"), plate("京A12345")}, 2);
    CHECK(twice.take().empty());
    twice.see({plate("京A12345"), plate("京A12345")}, 5);
    CHECK(twice.take() == "京A12345 " && twice.visible() == 1);

    // 完全不同的车互不影响
    Road busy;
    busy.see({plate("京A12345"), plate("沪B66666"), plate("粤BD12345", 0.9F, "绿色")}, 5);
    CHECK(busy.visible() == 3 && busy.take().size() == std::string("京A12345 沪B66666 粤BD12345 ").size());
}

void testConfig()
{
    PlateVoterConfig config;
    config.min_votes = 1;
    config.min_score = 0.5F;
    config.repeat_ms = 1000;
    Road road(config);
    road.see({plate("京A12345", 0.6F)});
    CHECK(road.take() == "京A12345 ");
    road.wait(1001);
    road.see({plate("京A12345", 0.6F)});
    CHECK(road.take() == "京A12345 ");
}

// ---------- 名单 ----------

void write(const std::string &name, const std::string &text)
{
    std::ofstream(g_dir + "/" + name, std::ios::binary) << text;
}

std::string read(const std::string &name)
{
    std::ifstream file(g_dir + "/" + name, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

int count(const std::string &text, const std::string &part)
{
    int found = 0;
    for (std::size_t pos = 0; (pos = text.find(part, pos)) != std::string::npos; pos += part.size()) {
        ++found;
    }
    return found;
}

void testWatchlist()
{
    nodes::PlateWatchlist list;
    CHECK(!list.load(g_dir + "/no_such_file.csv") && list.size() == 0U);
    // 表格软件保存的格式：开头有 BOM、Windows 换行、带引号；中间夹着各种坏行
    write("list.csv", "\xEF\xBB\xBF车牌号,原因\r\n京A12345, 模拟：套牌 \r\n\r\n# 说明\r\n沪B66666,\"未年检,\"\"多次\"\"\"\r\n"
                      "A123,太短\r\n,没有车牌\r\n粤BD12345\r\n京A12345,重复\r\n\xBE\xA9\x41\x31\x32\x33\x34\x35,GBK\r\n"
                      "京A00000,\xCC\xD7\r\n川A99999,最后一行没有换行");
    CHECK(list.load(g_dir + "/list.csv") && list.size() == 4U);
    const auto reason = [&](const char *plate) { return list.find(plate) ? *list.find(plate) : "-"; };
    CHECK(reason("京A12345") == "模拟：套牌" && reason("沪B66666") == "未年检,\"多次\"");
    CHECK(reason("粤BD12345").empty() && reason("川A99999") == "最后一行没有换行");
    CHECK(reason("京A12346") == "-" && reason("京A1234") == "-" && reason("京A00000") == "-");  // 必须完全一致
    write("empty.csv", "");
    CHECK(list.load(g_dir + "/empty.csv") && list.size() == 0U);
}

// ---------- 记录和标记重点 ----------

class Recording {
public:
    // 假的标记脚本把每次调用写进 marks；存在 slow、fail 文件时模拟对应的情况
    explicit Recording(const std::string &watchlist = "京A12345,模拟：套牌\n", bool can_mark = true)
    {
        write("watch.csv", watchlist);
        write("mark.sh", "cd '" + g_dir + "'\n[ -f slow ] && sleep 0.4\n[ -f hang ] && exec sleep 30\n"
                         "echo \"$1\" >>marks\n[ ! -f fail ]\n");
        for (const char *name : {"marks", "slow", "fail", "hang"}) {
            ::unlink((g_dir + "/" + name).c_str());
        }
        nodes::PlateMonitorConfig config;
        config.watchlist_path = g_dir + "/watch.csv";
        config.mark_script = can_mark ? g_dir + "/mark.sh" : "";
        config.mark_retry_ms = 50;
        config.mark_timeout_ms = 1000;
        monitor.open(config);
        monitor.beginRecording(g_dir + "/video.mp4");
    }

    void see(const std::vector<AiDetection> &detections, unsigned segments, int frames = 5)
    {
        for (int i = 0; i < frames; ++i) {
            now_us_ += 166000;
            records += monitor.process(now_us_, detections, kStartUs, segments);
        }
    }

    // 画面中没有车时继续推进，直到标记脚本运行够次数
    bool marks(int expected, unsigned segments)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (count(read("marks"), "mark") < expected && std::chrono::steady_clock::now() < deadline) {
            see({}, segments, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        see({}, segments, 1);
        return count(read("marks"), "mark") == expected;
    }

    static constexpr std::int64_t kStartUs = 7000000;  // 录像从这个时刻开始
    nodes::PlateMonitor monitor;
    int records = 0;  // process 报告了几次新记录

private:
    std::int64_t now_us_ = kStartUs + 2000000;
};

void testRecords()
{
    Recording recording;
    CHECK(recording.monitor.lastHit().id.empty() && recording.monitor.recentJson() == "[]");
    recording.see({plate("沪B66666", 0.9F, "黄色")}, 1);
    CHECK(recording.monitor.lastHit().id.empty() && recording.marks(0, 1));  // 不在名单中，不标记
    recording.see({plate("京A12345"), plate("沪B66666")}, 1);
    CHECK(recording.marks(1, 1));
    recording.monitor.finish(1);

    const std::string log = read("video_plates.jsonl");
    CHECK(count(log, "\n") == 2);
    const std::string first = log.substr(0, log.find('\n'));
    CHECK(first.find("\"plate\":\"沪B66666\",\"color\":\"黄色\",\"double_line\":false,\"score\":0.900") != std::string::npos);
    CHECK(first.find("\"recording\":\"video.mp4\",\"video_ms\":2166,\"hit\":false,\"reason\":\"\"}") != std::string::npos);
    const std::string second = log.substr(first.size() + 1U);
    CHECK(second.find("\"hit\":true,\"reason\":\"模拟：套牌\"") != std::string::npos);

    const nodes::PlateMonitor::Hit hit = recording.monitor.lastHit();
    CHECK(hit.id.size() == 36U && second.find("\"id\":\"" + hit.id + "\"") != std::string::npos);
    CHECK(first.find(hit.id) == std::string::npos && hit.plate == "京A12345" && hit.reason == "模拟：套牌" && !hit.time.empty());
    const nodes::PlateMonitor::Stats &stats = recording.monitor.stats();
    CHECK(stats.vehicles == 2U && stats.hits == 1U && stats.marks == 1U && stats.readings == 15U);
    CHECK(recording.records == 2);

    // 网页上的列表：新的在前，只留最近 20 条
    std::string recent = recording.monitor.recentJson();
    CHECK(recent.find("\"plate\":\"京A12345\",\"color\":\"蓝色\",\"hit\":true,\"reason\":\"模拟：套牌\"},{") != std::string::npos);
    CHECK(recent.find("京A12345") < recent.find("沪B66666") && recent.front() == '[' && recent.back() == ']');
    for (int i = 10; i < 32; ++i) {
        const std::string digits = std::to_string(i);
        recording.see({plate("粤C" + digits + digits + "0")}, 1);
    }
    recent = recording.monitor.recentJson();
    CHECK(count(recent, "\"plate\"") == 20 && recent.find("粤C31310") < recent.find("粤C12120"));
    CHECK(count(recent, "粤C11110") == 0);
}

void testMarkSegments()
{
    Recording recording;
    recording.see({plate("京A12345")}, 0);
    recording.see({}, 0, 20);
    CHECK(count(read("marks"), "mark") == 0);  // 录像文件还没有出现，先等着
    CHECK(recording.marks(1, 1));
    recording.see({plate("京A12345")}, 1, 20);
    CHECK(recording.marks(1, 1));  // 同一段只标一次
    CHECK(recording.marks(1, 2));  // 换段时车已经不在画面里，不标
    recording.see({plate("京A12345")}, 3, 20);
    CHECK(recording.marks(2, 3));  // 又看到了，标记新的一段

    // 脚本慢时不等它，也不重复启动
    write("slow", "");
    const auto start = std::chrono::steady_clock::now();
    recording.see({plate("京A12345")}, 4, 20);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300));
    CHECK(recording.marks(3, 4));

    // 停止录像时，还没标完的要等它标完
    recording.see({plate("京A12345")}, 5, 1);
    recording.monitor.finish(5);
    CHECK(count(read("marks"), "mark") == 4 && recording.monitor.stats().marks == 4U);
}

void testMarkFailures()
{
    {
        // 失败后隔一会儿重试，成功后不再标
        Recording recording;
        write("fail", "");
        recording.see({plate("京A12345")}, 1);
        CHECK(recording.marks(1, 1));
        ::unlink((g_dir + "/fail").c_str());
        CHECK(recording.marks(2, 1));
        recording.see({plate("京A12345")}, 1, 20);
        CHECK(recording.marks(2, 1) && recording.monitor.stats().marks == 1U);
    }
    {
        // 一直失败就放弃，不影响记录
        Recording recording;
        write("fail", "");
        recording.see({plate("京A12345")}, 1);
        CHECK(recording.marks(5, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(recording.marks(5, 1) && recording.monitor.stats().marks == 0U);
        CHECK(count(read("video_plates.jsonl"), "\n") == 1);
    }
    {
        // 卡住的脚本不能让程序退不出来
        Recording recording;
        write("hang", "");
        recording.see({plate("京A12345")}, 1);
        const auto start = std::chrono::steady_clock::now();
        recording.monitor.finish(1, 300);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    }
    {
        // 没有标记脚本、没有名单：只记录
        Recording recording("京A12345,x\n", false);
        recording.see({plate("京A12345")}, 1);
        recording.monitor.finish(1);
        CHECK(read("marks").empty() && recording.monitor.stats().hits == 1U);

        nodes::PlateMonitor monitor;
        nodes::PlateMonitorConfig config;
        config.watchlist_path = g_dir + "/no_such_file.csv";
        monitor.open(config);
        monitor.beginRecording("/proc/no_such_folder/a.mp4");  // 记录也写不了
        for (int i = 1; i < 10; ++i) {
            monitor.process(i * 100000, {plate("京A12345")}, -1, 1);
        }
        monitor.finish(1);
        CHECK(monitor.stats().vehicles == 1U && monitor.stats().hits == 0U);
    }
}

}  // namespace

int main()
{
    char dir[] = "/tmp/test_plate_events.XXXXXX";
    if (!::mkdtemp(dir)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = dir;
    testOneVehicle();
    testMisread();
    testSimilarVehicles();
    testConfig();
    testWatchlist();
    testRecords();
    testMarkSegments();
    testMarkFailures();

    if (g_failures == 0 && std::system(("rm -r -- '" + g_dir + "'").c_str()) != 0) {
        std::printf("cannot remove %s\n", dir);
    }
    std::printf("test_plate_events: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
