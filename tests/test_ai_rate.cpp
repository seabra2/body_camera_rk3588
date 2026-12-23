// AI 检测频率调节的单元测试：什么时候减慢、减到多慢、什么时候恢复。时间由测试给出，不用真的等待。

#include "nodes/AiRateController.hpp"

#include <cstdio>
#include <string>

namespace {

using nodes::AiRateConfig;
using nodes::AiRateController;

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

// 每次 step 过 1 秒
class Bench {
public:
    explicit Bench(const AiRateConfig &config = {}) : rate(config) { rate.update(sample_); }

    void step(int seconds, double temperature = 50.0, unsigned sent = 30, unsigned dropped = 0, unsigned waits = 0)
    {
        for (int i = 0; i < seconds; ++i) {
            sample_.time_ms += 1000;
            sample_.temperature_c = temperature;
            sample_.ai_sent += sent;
            sample_.ai_dropped += dropped;
            sample_.record_waits += waits;
            const std::uint32_t before = rate.interval();
            const bool changed = rate.update(sample_);
            CHECK(changed == (rate.interval() != before));
            changes += changed ? 1 : 0;
        }
    }
    bool is(std::uint32_t interval, const std::string &reason) const
    {
        return rate.interval() == interval && reason == rate.reason();
    }

    AiRateController rate;
    int changes = 0;

private:
    AiRateController::Sample sample_;
};

void testNormal()
{
    Bench bench;
    bench.step(600);
    bench.step(60, -1.0);                // 读不到温度
    bench.step(60, 79.9);                // 接近但没有超过
    bench.step(60, 50.0, 30, 5);         // 偶尔丢帧
    for (int i = 0; i < 30; ++i) {
        bench.step(1, 50.0, 30, 20);     // 只有一秒处理不过来
        bench.step(1);
    }
    CHECK(bench.is(1, "") && bench.changes == 0);
}

void testTemperature()
{
    Bench bench;
    bench.step(1, 80.0);
    CHECK(bench.is(2, "temperature"));
    bench.step(4, 85.0);
    CHECK(bench.is(2, "temperature"));  // 等效果出来
    bench.step(1, 85.0);
    CHECK(bench.is(4, "temperature"));
    bench.step(10, 85.0);
    CHECK(bench.is(15, "temperature"));  // 8 的下一档是 15，不会超过上限
    bench.step(100, 95.0);
    CHECK(bench.is(15, "temperature"));

    bench.step(300, 75.0);  // 降下来一些，但还没有低于恢复温度
    CHECK(bench.is(15, "temperature"));
    bench.step(9, 71.0);
    CHECK(bench.is(15, "temperature"));
    bench.step(1, 71.0);
    CHECK(bench.is(7, "temperature"));
    bench.step(10, 71.0);
    CHECK(bench.is(3, "temperature"));
    bench.step(10, 71.0);
    CHECK(bench.is(1, ""));
}

void testAiBusy()
{
    AiRateConfig config;
    config.base_interval = 5;
    Bench bench(config);
    CHECK(bench.is(5, ""));
    bench.step(1, 50.0, 6, 3);
    CHECK(bench.is(5, ""));
    bench.step(1, 50.0, 6, 3);
    CHECK(bench.is(10, "ai_busy"));
    bench.step(10);
    CHECK(bench.is(5, ""));  // 不会比设定的更快
}

void testRecordFirst()
{
    Bench bench;
    bench.step(1, 50.0, 30, 0, 1);
    CHECK(bench.is(15, "record_busy"));  // 直接降到最慢
    bench.step(5, 50.0, 2);
    bench.step(1, 50.0, 2, 0, 1);
    bench.step(9, 50.0, 2);
    CHECK(bench.is(15, "record_busy"));  // 又满了一次，重新计时
    bench.step(1, 50.0, 2);
    CHECK(bench.is(7, "record_busy"));
}

// 一恢复就又处理不过来：变化要越来越少
void testNoFlapping()
{
    Bench bench;
    const auto load = [&](int seconds) {
        for (int i = 0; i < seconds; ++i) {
            bench.step(1, 50.0, 30 / bench.rate.interval(), bench.rate.interval() == 1U ? 15 : 0);
        }
    };
    load(600);
    const int first = bench.changes;
    load(600);
    CHECK(first <= 14 && bench.changes - first <= 10);

    // 之后一直正常，恢复后重新按最短的时间等待
    bench.step(400);
    CHECK(bench.is(1, ""));
    bench.step(2, 50.0, 30, 20);
    CHECK(bench.is(2, "ai_busy"));
    bench.step(10);
    CHECK(bench.is(1, ""));
}

void testLimits()
{
    AiRateConfig config;
    config.enabled = false;
    Bench off(config);
    off.step(20, 99.0, 30, 30, 5);
    CHECK(off.is(1, ""));

    config.enabled = true;
    config.base_interval = 20;  // 设定的比上限还慢，保持设定值
    Bench slow(config);
    slow.step(20, 99.0, 30, 30, 5);
    CHECK(slow.is(20, ""));

    config.base_interval = 0;
    config.max_interval = 0;
    CHECK(AiRateController(config).interval() == 1U);

    // 5 秒内认够 3 次：至少要检测 4 次
    CHECK(AiRateController::maxIntervalForVotes(30, 5000, 3) == 37U);
    CHECK(AiRateController::maxIntervalForVotes(30, 1000, 9) == 3U);
    CHECK(AiRateController::maxIntervalForVotes(30, 10, 3) == 1U);
}

}  // namespace

int main()
{
    testNormal();
    testTemperature();
    testAiBusy();
    testRecordFirst();
    testNoFlapping();
    testLimits();
    std::printf("test_ai_rate: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
