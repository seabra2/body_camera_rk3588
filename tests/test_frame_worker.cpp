// 帧池和分支工作线程的单元测试：队列满时的两种策略、失败隔离、退出时不丢帧也不卡住。

#include "nodes/FramePool.hpp"
#include "nodes/FrameWorker.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using nodes::FramePool;
using nodes::FramePtr;
using nodes::FrameWorker;
using Clock = std::chrono::steady_clock;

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

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

FramePtr makeFrame(FramePool &pool, std::uint64_t seq, bool last = false)
{
    const auto frame = pool.acquire(1000);
    std::fill(frame->storage.begin(), frame->storage.end(), static_cast<std::uint8_t>(seq));
    frame->info.seq = seq;
    frame->is_last = last;
    return frame;
}

void testPool()
{
    auto pool = std::make_unique<FramePool>();
    CHECK(!pool->acquire(0) && errno == EINVAL);

    FramePtr first = makeFrame(*pool, 1);
    const FramePtr second = makeFrame(*pool, 2, true);
    CHECK(static_cast<const std::uint8_t *>(first->info.data)[999] == 1 && !first->is_last);
    CHECK(static_cast<const std::uint8_t *>(second->info.data)[0] == 2 && second->is_last);

    // 还有人用就不能回收，最后一个使用者放手后才重复使用同一块内存
    const void *memory = first->info.data;
    FramePtr shared = first;
    first.reset();
    CHECK(makeFrame(*pool, 3)->info.data != memory && pool->allocated() == 3);
    shared.reset();
    CHECK(makeFrame(*pool, 4)->info.data == memory && pool->allocated() == 3);

    // 重复使用时，上一帧的说明要清掉，尺寸可以改变
    const auto resized = pool->acquire(500);
    CHECK(resized->info.size == 500 && resized->storage.size() == 500 && resized->info.data == resized->storage.data());
    CHECK(resized->info.seq == 0 && !resized->is_last);

    pool.reset();  // 池子先销毁，借出的帧仍然有效
    CHECK(static_cast<const std::uint8_t *>(second->info.data)[0] == 2);
}

void testWaitKeepsEveryFrame()
{
    FramePool pool;
    FrameWorker worker("record", 4, FrameWorker::WhenFull::Wait);
    std::vector<std::uint64_t> seen;
    int last_flags = 0;
    worker.start([&](const media::MediaFrame &frame, bool last) {
        sleepMs(2);
        seen.push_back(frame.seq);
        last_flags += last;
        return true;
    });
    for (std::uint64_t i = 0; i < 50; ++i) {
        CHECK(worker.push(makeFrame(pool, i, i == 49)));
    }
    CHECK(worker.finish());  // 队列里剩余的帧也要处理完
    bool ordered = seen.size() == 50;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        ordered = ordered && seen[i] == i;
    }
    const FrameWorker::Stats stats = worker.stats();
    CHECK(ordered && last_flags == 1);
    CHECK(stats.processed == 50 && stats.dropped == 0 && stats.max_depth == 4 && stats.max_wait_ms > 0.5);
    CHECK(pool.allocated() <= 6);  // 队列 4 帧、处理中 1 帧、正在送入 1 帧
    CHECK(!worker.push(makeFrame(pool, 99)));
}

void testDropOldestNeverWaits()
{
    FramePool pool;
    FrameWorker worker("preview", 2, FrameWorker::WhenFull::DropOldest);
    std::vector<std::uint64_t> seen;
    std::atomic<bool> release{false};
    worker.start([&](const media::MediaFrame &frame, bool) {
        while (!release) {
            sleepMs(1);
        }
        seen.push_back(frame.seq);
        return true;
    });
    CHECK(worker.push(makeFrame(pool, 0)));
    sleepMs(30);  // 第 0 帧已被取走并卡在处理中
    const Clock::time_point start = Clock::now();
    for (std::uint64_t i = 1; i < 100; ++i) {
        worker.push(makeFrame(pool, i));
    }
    CHECK(msSince(start) < 200.0);
    release = true;
    CHECK(worker.finish());
    CHECK((seen == std::vector<std::uint64_t>{0, 98, 99}));  // 留下的是最新的两帧
    CHECK(worker.stats().dropped == 97 && worker.stats().processed == 3);
}

void testFailureReleasesBlockedPush()
{
    for (const bool throws : {false, true}) {
        FramePool pool;
        FrameWorker worker("failing", 1, FrameWorker::WhenFull::Wait);
        worker.start([&](const media::MediaFrame &, bool) -> bool {
            sleepMs(50);
            if (throws) {
                throw std::runtime_error("模拟的异常");
            }
            return false;
        });
        const Clock::time_point start = Clock::now();
        bool accepted = true;
        for (int i = 0; i < 5 && accepted; ++i) {
            accepted = worker.push(makeFrame(pool, 1));
        }
        CHECK(!accepted && msSince(start) < 2000.0);
        CHECK(worker.failed() && !worker.finish() && worker.stats().processed == 0);
    }
}

void testFinishWithoutFrames()
{
    FrameWorker never_started("idle", 1, FrameWorker::WhenFull::Wait);
    CHECK(never_started.finish() && never_started.finish());
    FrameWorker idle("idle", 0, FrameWorker::WhenFull::Wait);  // 容量至少为 1
    idle.start([](const media::MediaFrame &, bool) { return true; });
    FramePool pool;
    CHECK(idle.push(makeFrame(pool, 1)) && idle.finish() && idle.stats().processed == 1);

    // 不调用 finish 直接析构：丢弃剩余的帧，但不能卡住或泄漏
    std::atomic<int> count{0};
    {
        FrameWorker worker("destroyed", 8, FrameWorker::WhenFull::Wait);
        worker.start([&](const media::MediaFrame &, bool) {
            sleepMs(20);
            ++count;
            return true;
        });
        for (int i = 0; i < 8; ++i) {
            worker.push(makeFrame(pool, 1));
        }
    }
    CHECK(count <= 2);
}

// 处理函数不返回时，finish 到时间就放弃；之后恢复了仍能正常结束
void testFinishTimesOut()
{
    FramePool pool;
    std::atomic<bool> release{false};
    std::atomic<int> count{0};
    FrameWorker worker("stuck", 4, FrameWorker::WhenFull::DropOldest);
    worker.start([&](const media::MediaFrame &, bool) {
        ++count;
        while (!release) {
            sleepMs(1);
        }
        return true;
    });
    CHECK(worker.push(makeFrame(pool, 0)));
    while (count == 0) {
        sleepMs(1);
    }
    CHECK(worker.push(makeFrame(pool, 1)) && !worker.stuck());
    const Clock::time_point start = Clock::now();
    CHECK(!worker.finish(100) && msSince(start) >= 100.0 && msSince(start) < 1000.0);
    CHECK(worker.stuck() && worker.failed() && !worker.push(makeFrame(pool, 2)));
    release = true;
    CHECK(!worker.finish() && !worker.stuck() && count == 1);

    FrameWorker normal("normal", 4, FrameWorker::WhenFull::Wait);
    normal.start([](const media::MediaFrame &, bool) { return true; });
    CHECK(normal.push(makeFrame(pool, 0)) && normal.finish(5000) && !normal.stuck() && normal.stats().processed == 1);
    FrameWorker never_started("idle", 1, FrameWorker::WhenFull::Wait);
    CHECK(never_started.finish(0) && !never_started.stuck());
}

}  // namespace

int main()
{
    testPool();
    testWaitKeepsEveryFrame();
    testDropOldestNeverWaits();
    testFailureReleasesBlockedPush();
    testFinishWithoutFrames();
    testFinishTimesOut();
    std::printf("test_frame_worker: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures,
                g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
