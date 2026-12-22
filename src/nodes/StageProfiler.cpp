#include "nodes/StageProfiler.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace nodes {

void StageProfiler::openFromEnv()
{
    const char *env = std::getenv("RECORD_APP_PROFILE");
    enabled_ = env && env[0] != '\0' && std::strcmp(env, "0") != 0;
    frame_count_ = 0;
    frame_start_ms_ = 0;
    window_start_ms_ = nowMs();
    if (enabled_) {
        std::printf("record_app: profiling enabled via RECORD_APP_PROFILE=%s\n", env);
    }
}

void StageProfiler::beginFrame()
{
    if (!enabled_) {
        return;
    }
    frame_start_ms_ = nowMs();
}

void StageProfiler::recordStage(const char *name, std::int64_t start_ms, std::int64_t end_ms)
{
    if (!enabled_) {
        return;
    }
    std::printf("record_app: profile stage=%s elapsed_ms=%lld\n",
                name ? name : "unknown",
                static_cast<long long>(end_ms - start_ms));
}

void StageProfiler::endFrame()
{
    if (!enabled_) {
        return;
    }
    ++frame_count_;
    const std::int64_t now_ms = nowMs();
    if ((now_ms - window_start_ms_) >= 1000) {
        const double seconds = static_cast<double>(now_ms - window_start_ms_) / 1000.0;
        const double fps = seconds > 0.0 ? static_cast<double>(frame_count_) / seconds : 0.0;
        std::printf("record_app: profile frames=%llu effective_fps=%.2f frame_total_ms=%lld\n",
                    static_cast<unsigned long long>(frame_count_),
                    fps,
                    static_cast<long long>(now_ms - frame_start_ms_));
        frame_count_ = 0;
        window_start_ms_ = now_ms;
    }
}

std::int64_t StageProfiler::nowMs()
{
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (static_cast<std::int64_t>(ts.tv_sec) * 1000LL) +
           (static_cast<std::int64_t>(ts.tv_nsec) / 1000000LL);
}

}  // namespace nodes
