// 车牌识别结果的后续处理：投票去重、比对名单、写记录、标记重点。不需要模型和开发板。

#include "nodes/PlateVoter.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

using nodes::AiDetection;
using nodes::PlateVoter;
using nodes::PlateVoterConfig;

int g_checks = 0;
int g_failures = 0;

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

}  // namespace

int main()
{
    testOneVehicle();
    testMisread();
    testSimilarVehicles();
    testConfig();

    std::printf("test_plate_events: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
